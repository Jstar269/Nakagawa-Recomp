# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import ast
import contextlib
import hashlib
import io
import json
import multiprocessing
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import threading
import types
import unittest
import zlib
from typing import Any, Callable, Iterator, cast
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import build_profile
import publication_policy
import publish_audit
import nk_cli
import title_codegen_plan
from nk_core import decrypt_tool, disc_expand_tool, package_cache
from nk_doctor_checks import check_runtime_package_cache
from nk_doctor_core import Report
from makefile_text import read_makefile  # noqa: E402


def _per_module_import_rows(module_count: int, nid_count: int,
                            name: str | None = None) -> list[dict[str, Any]]:
    """The planner's own per-module ``unsupported_imports`` rows (_make_input_images).

    A game of many modules imports the same NIDs from each, so the row count is modules
    times NIDs. 59 modules of 2364 NIDs are the measured shape of Ape Escape Academy
    (#3362): 139,476 rows, 26 MB as the planner wrote them before it folded them.
    """
    return [
        {
            "boundary": f"PSP import main:0x{nid:08x}",
            "module": f"{module:03d}_module.bin",
            "library": "main",
            "nid": f"0x{nid:08x}",
            "name": name,
            "classification": "missing",
            "status": "in the works",
            "tracking_issue": None,
        }
        for module in range(module_count)
        for nid in range(0x200000, 0x200000 + nid_count)
    ]


def _aot_gap_report(cache: dict, region_count: int) -> str:
    """A synthetic build-report body in the planner's own AOT-gap record shape.

    Records, not filler text: the planner writes one record per AOT gap, so a
    report that grows with the title also grows proportionally in structural
    nodes and comma separators. 6000 records is about 1.3 MB, the measured
    size of a flagship build report, so the fixture reproduces that route.
    """
    return str(package_cache.canonical_json({
        "cache": cache,
        "unsupported": {
            "regions": [
                {
                    "boundary": f"AOT function at 0x{index:08x}",
                    "entry_address": f"0x{index:08x}",
                    "module": "executable region",
                    "reason": "no analyzed AOT span; interpreted by the AOT-gap floor (#118)",
                    "status": "in the works",
                    "tracking_issue": 118,
                }
                for index in range(region_count)
            ]
        },
    }))


JUNCTION_TAG = 0xA0000003
CLOUD_TAG = 0x9000601A


def _link_folder(link: Path, target: Path) -> None:
    """A real link to a folder: a junction on Windows, which needs no privilege, else a symlink."""
    if sys.platform == "win32":
        import _winapi

        _winapi.CreateJunction(str(target), str(link))
    else:
        link.symlink_to(target, target_is_directory=True)


_barrier: Any = None


def _use_barrier(barrier: Any) -> None:
    global _barrier
    _barrier = barrier


def _run_rounds(work: Callable[[Path], None], roots: list[Path]) -> list[str]:
    errors = []
    for root in roots:
        _barrier.wait(60)
        try:
            work(root)
        except Exception as exc:  # The other processes wait for this one's next round.
            errors.append(f"{root.name}: {type(exc).__name__}: {exc}")
    return errors


def in_four_processes(work: Callable[[Path], None], roots: list[Path]) -> list[str]:
    """Run ``work``, a function of a module, on each root in four processes at once.

    Returns what went wrong in any of them.
    """
    context = multiprocessing.get_context("spawn")
    with context.Pool(4, _use_barrier, (context.Barrier(4),)) as pool:
        runs = pool.starmap_async(_run_rounds, [(work, roots)] * 4, chunksize=1)
        return [error for errors in runs.get(120) for error in errors]


TOOL_BYTES = b"synthetic tool " * 4096


def _slow_compiler(command: list[str], **_options: Any) -> types.SimpleNamespace:
    """Write the output a piece at a time, as a compiler does, and link only whole objects."""
    for argument in command:
        if argument.endswith(".o") and "-c" not in command and Path(argument).read_bytes() != TOOL_BYTES:
            return types.SimpleNamespace(returncode=1, stdout="", stderr=f"{argument} is not whole")
    with open(command[command.index("-o") + 1], "wb", buffering=0) as output:
        for start in range(0, len(TOOL_BYTES), 1024):
            output.write(TOOL_BYTES[start:start + 1024])
    return types.SimpleNamespace(returncode=0, stdout="", stderr="")


def _build_both_tools(root: Path) -> None:
    for module in (decrypt_tool, disc_expand_tool):
        with mock.patch.object(module, "_compiler", return_value="synthetic-cc"), \
                mock.patch.object(module.subprocess, "run", side_effect=_slow_compiler):
            tool = module.find_or_build_tool(root)
        # Another process that still builds would change the tool under this one's reads.
        for _ in range(20):
            for attempts_left in range(20, -1, -1):
                try:
                    data = tool.read_bytes()
                    break
                except PermissionError:
                    # Windows can refuse Python's open() while another process is still renaming
                    # the finished tool into place.
                    if not attempts_left:
                        raise
                    time.sleep(0.05)
            if data != TOOL_BYTES:
                raise AssertionError(f"{tool.name} is not whole")


def _stop_package_build(root: Path, target: Path, stop: str, cached: bool) -> None:
    """Exit without unwinding the real swap or its caller's cleanup (#6399)."""
    disc = target.name
    cache = root / "cache"
    build = root / "new"
    package = package_cache.read_bounded_json(build / "package.json")
    identity = package["title_input_identity"]
    key = package["cache"]["key"]
    record = package_cache.local_title_input_identity_path(target.parents[1], disc)
    flushed = False

    def observe(frame, event, function):
        nonlocal flushed
        if event == "c_return" and function is os.fsync:
            flushed = True

    def interrupt(event, args):
        if event == "os.rename":
            source, destination = map(Path, args[:2])
            if source == target and stop == "before backup":
                os._exit(71 if flushed else 72)
            if destination == target and stop in ("after backup", "restore folder"):
                os._exit(71)
            if destination == record and stop in ("before record", "restore record"):
                os._exit(71)
            if source.parent == cache and "rollback" in destination.parts and stop == "after note":
                os._exit(71)
        if (event == "os.remove" and Path(args[0]).parent == cache
                and stop in ("after record", "restore done")):
            os._exit(71)
        if (event == "shutil.rmtree" and Path(args[0]).parent == cache
                and stop in ("after record", "after note")):
            os._exit(71)

    sys.setprofile(observe)
    sys.addaudithook(interrupt)
    if stop.startswith("restore"):
        nk_cli._restore_interrupted_swap(target, cache)
    elif cached:
        nk_cli._promote_cache_entry(
            build, target, cache, key, root, disc,
            record=lambda: nk_cli._write_title_input_identity(root, identity, target))
    else:
        nk_cli._package_promote(types.SimpleNamespace(
            args=types.SimpleNamespace(target="host"), build_dir=build, cache_dir=cache,
            cache_key=key, disc_id=disc, entry_root=None, native_only=False, package_started=0.0,
            reporter=mock.Mock(is_json_stdout=True), stage_observer=None, target_dir=target,
            title_input_identity=identity, user_root=root))


class PackageCacheTests(unittest.TestCase):
    def test_build_rejects_reparse_metadata_before_using_package_folders(self) -> None:
        root = self.root.resolve()
        disc = "ABCD12345"
        cache_dir = root / "cache" / "packages" / disc
        pc_package = root / "packages" / disc
        android_package = nk_cli.android_export_root(root, disc) / "packages" / disc
        for path in (cache_dir, pc_package, android_package):
            path.mkdir(parents=True)

        state = types.SimpleNamespace(
            actual_hash="a" * 64, cache_dir=cache_dir, cached_header=None, disc_id=disc,
            entry={"title_id": "synthetic-allegrex-v1"}, manifest={},
            manifest_cache_path=root / "manifest.json", module_dir=None,
            reporter=mock.Mock(is_json_stdout=True), stage_observer=None,
            title_input_identity={"disc": {"id": disc, "disc_version": None}},
            user_root=root, decrypted_eboot=None, expected_hash=None, iso_path=None,
            manifest_selected=None, manifest_source=None, preflight=None, selected=None,
            uses_decrypted_eboot=False,
        )
        lstat = Path.lstat
        for candidate, target, stage in (
            (pc_package.parent, "host", nk_cli._package_cache_check),
            (pc_package, "host", nk_cli._package_cache_check),
            (android_package.parents[1], "android", nk_cli._package_cache_check),
            (cache_dir.parent, "host", nk_cli._package_extract),
            (cache_dir, "host", nk_cli._package_extract),
        ):
            with self.subTest(target=target, component=candidate.relative_to(root)):
                state.args = mock.Mock(target=target, code_hook_package=None, ace_cull=False)

                def inspect(path: Path, checked: Path = candidate) -> os.stat_result | types.SimpleNamespace:
                    if path == checked:
                        return types.SimpleNamespace(
                            st_mode=stat.S_IFDIR, st_reparse_tag=JUNCTION_TAG,
                            st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)
                    return lstat(path)

                with (
                    mock.patch.object(Path, "lstat", inspect),
                    mock.patch.object(nk_cli, "_select_enhancement_package",
                                      return_value=(None, pc_package)),
                    mock.patch.object(nk_cli, "_restore_interrupted_swap") as restore,
                    mock.patch.object(nk_cli, "_current_package_cache_key") as read_key,
                    mock.patch.object(Path, "mkdir") as mkdir,
                    mock.patch.object(Path, "write_text") as write_text,
                ):
                    # Keep the old path read-only if it gets past the guard.
                    restore.side_effect = read_key.side_effect = mkdir.side_effect = AssertionError(
                        "package route passed its directory guard")
                    with self.assertRaisesRegex(nk_cli.PackageBuildError, "is a link to another folder"):
                        stage(state)
                    restore.assert_not_called()
                    read_key.assert_not_called()
                    mkdir.assert_not_called()
                    write_text.assert_not_called()

    def test_each_package_folder_is_checked_for_links_files_and_access(self) -> None:
        root = self.root.resolve()
        parent = root / "cache" / "packages"
        parent.mkdir(parents=True)
        folder = parent / "ABCD12345"
        name = "cache/packages/ABCD12345"

        def check(child: Path = folder / "entries") -> Path:
            checked: Path = nk_cli._require_package_directory(root, child, "Package cache")
            return checked

        self.assertEqual(check(), folder / "entries", "a folder not made yet is accepted")
        folder.write_text("a file", encoding="ascii")
        with self.assertRaisesRegex(
                nk_cli.PackageBuildError,
                f"^{name} in the Nakagawa data folder is not a folder. Move or delete it"):
            check()
        folder.unlink()

        elsewhere = root / "moved-cache"
        elsewhere.mkdir()
        _link_folder(folder, elsewhere)
        with self.assertRaisesRegex(
                nk_cli.PackageBuildError,
                f"^{name} in the Nakagawa data folder is a link to another folder. Replace it"):
            check()
        # The data root itself may be a link: the player chose that folder.
        linked_root = root / "linked-root"
        _link_folder(linked_root, elsewhere)
        self.assertEqual(
            nk_cli._require_package_directory(linked_root, linked_root / "cache", "Package cache"),
            elsewhere / "cache")
        with self.assertRaisesRegex(nk_cli.PackageBuildError, "escaped the per-user data directory"):
            check(parent / ".." / "packages" / "ABCD12346")

        lstat = Path.lstat

        def cloud(path: Path) -> Any:
            if path == parent:
                return types.SimpleNamespace(
                    st_mode=stat.S_IFDIR, st_reparse_tag=CLOUD_TAG,
                    st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)
            return lstat(path)

        def deny(path: Path) -> Any:
            if path == parent:
                raise PermissionError(13, "Permission denied")
            return lstat(path)

        with mock.patch.object(Path, "lstat", cloud):
            check(parent / "ABCD12346")
        with mock.patch.object(Path, "lstat", deny), self.assertRaisesRegex(
                nk_cli.PackageBuildError,
                r"could not open cache/packages in its data folder \(Permission denied\)\. Check"):
            check()

    def test_no_build_stage_uses_a_linked_package_folder(self) -> None:
        """#4661: a package or cache folder that is a real link stops the stage that would use
        it, and the folder it leads to keeps what it holds."""
        disc = "ABCD12345"
        linked = "is a link to another folder"

        def cache_check(root: Path, paths: dict[str, Path]) -> None:
            state = types.SimpleNamespace(
                actual_hash="a" * 64, cache_dir=paths["cache"], cached_header=None, disc_id=disc,
                entry={"title_id": "synthetic-allegrex-v1"}, manifest={},
                manifest_cache_path=root / "manifest.json", module_dir=None,
                reporter=mock.Mock(is_json_stdout=True), stage_observer=None,
                title_input_identity={"disc": {"id": disc, "disc_version": None}},
                user_root=root, args=mock.Mock(target="host", code_hook_package=None, ace_cull=False))
            with (
                mock.patch.object(nk_cli, "_select_enhancement_package",
                                  return_value=(None, paths["target"])),
                mock.patch.object(nk_cli, "_current_package_cache_key", return_value={}),
                mock.patch.object(package_cache, "cache_entry_root",
                                  return_value=paths["entry"].parent),
                mock.patch.object(package_cache, "aot_stage_root", return_value=paths["stage"]),
                mock.patch.object(title_codegen_plan, "_package_game_name", return_value="synthetic"),
            ):
                nk_cli._package_cache_check(state)

        def reuse(root: Path, paths: dict[str, Path]) -> None:
            nk_cli._promote_cache_entry(
                paths["entry"], paths["target"], paths["cache"], {}, root, disc)

        def promote(root: Path, paths: dict[str, Path], copy: Any = None) -> None:
            state = types.SimpleNamespace(
                args=types.SimpleNamespace(target="host"), build_dir=paths["build"],
                cache_dir=paths["cache"], cache_key={}, disc_id=disc, entry_root=None,
                native_only=False, package_started=0.0, reporter=mock.Mock(is_json_stdout=True),
                stage_observer=None, target_dir=paths["target"], title_input_identity={},
                user_root=root)
            with mock.patch.object(nk_cli, "_copy_package_tree_with_space_diagnostics",
                                   side_effect=copy or AssertionError("the stage went on")):
                nk_cli._package_promote(state)

        def promote_linked_staging(root: Path, paths: dict[str, Path]) -> None:
            promote(root, paths, lambda _build, staging, *_rest: _link_folder(
                staging, root / "outside"))

        def keep_stage(_root: Path, paths: dict[str, Path]) -> None:
            nk_cli._cache_aot_stage(paths["build"], [], paths["stage"], {}, {}, "synthetic",
                                    planner_accepted=False)

        def swap(_root: Path, paths: dict[str, Path]) -> None:
            nk_cli._swap_in_package_folder(paths["build"], paths["target"], paths["cache"])

        for index, (name, component, stage, message) in enumerate((
            ("cache check, package", "target", cache_check, linked),
            ("cache check, cache", "cache", cache_check, linked),
            ("cache check, entry", "entry", cache_check, linked),
            ("cache check, codegen stage", "stage", cache_check, linked),
            ("reuse, package", "target", reuse, linked),
            ("reuse, entry", "entry", reuse, linked),
            ("reuse, folder above the package", "packages", reuse, linked),
            ("promotion, package", "target", promote, linked),
            ("promotion, cache", "cache", promote, linked),
            ("promotion, folder above the package", "packages", promote, linked),
            ("promotion, staging", None, promote_linked_staging, linked),
            ("codegen stage", "stage", keep_stage, "not a safe directory"),
            ("swap", "target", swap, "Existing package destination is a symlink"),
        )):
            with self.subTest(name):
                root = self.root.resolve() / f"case-{index}"
                cache = root / "cache" / "packages" / disc
                paths = {
                    "cache": cache, "entry": cache / "entries" / "key" / "package",
                    "stage": cache / "aot" / "key", "build": root / "build",
                    "packages": root / "packages", "target": root / "packages" / "set" / disc,
                }
                outside = root / "outside"
                outside.mkdir(parents=True)
                backup = f"previous-{disc}-100"
                (outside / backup).mkdir()
                paths["build"].mkdir()
                if component is None:
                    paths["target"].parent.mkdir(parents=True)
                else:
                    paths[component].parent.mkdir(parents=True, exist_ok=True)
                    _link_folder(paths[component], outside)
                with self.assertRaisesRegex(nk_cli.PackageBuildError, message):
                    stage(root, paths)
                self.assertEqual([path.name for path in outside.iterdir()], [backup])

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory(prefix="package_cache_")
        self.root = Path(self.temp.name)
        self.inputs: dict[str, Any] = {
            "manifest": {"sha256": "1" * 64},
            "executable": {"sha256": "2" * 64},
            "modules": [],
            "psp_header": None,
        }
        self.identity: dict[str, Any] = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[],
            disc_id="TEST00001",
            region="TEST",
            disc_version="1.00",
            param_sfo={"DISC_ID": "TEST00001", "DISC_VERSION": "1.00"},
            container={
                "format": "iso9660", "volume_id": "CACHE_TEST",
                "size_bytes": 2048, "pvd_sector": 16, "sector_size": 2048,
            },
        )

    def tearDown(self) -> None:
        self.temp.cleanup()

    def test_identity_ignores_container_format_warnings(self) -> None:
        """inspect_iso records tolerated disc quirks under container["format_warnings"]; they are
        diagnostics, not identity: the record still validates and its digest does not move."""
        container = {
            "format": "iso9660", "volume_id": "CACHE_TEST",
            "size_bytes": 2048, "pvd_sector": 16, "sector_size": 2048,
            "format_warnings": ["PARAM.SFO TITLE is not UTF-8 (raw bytes 41 96 42)"],
        }
        identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[],
            disc_id="TEST00001",
            region="TEST",
            disc_version="1.00",
            param_sfo={"DISC_ID": "TEST00001", "DISC_VERSION": "1.00"},
            container=container,
        )
        self.assertEqual(identity, self.identity)
        self.assertEqual(
            package_cache.title_input_identity_digest(identity),
            package_cache.title_input_identity_digest(self.identity),
        )
        self.assertEqual(package_cache.title_input_identity_changes(self.identity, identity), ())
        self.assertIn("format_warnings", container, "the caller's metadata is not modified")

    def test_identity_ignores_source_format_of_a_compressed_disc(self) -> None:
        """inspect_iso adds source_format (cso, zso, chd) to the container metadata of an
        expanded image; it names the wrapper, not the disc, and stays out of the identity."""
        container = {**self.identity["container"], "source_format": "cso"}
        identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[],
            disc_id="TEST00001",
            region="TEST",
            disc_version="1.00",
            param_sfo={"DISC_ID": "TEST00001", "DISC_VERSION": "1.00"},
            container=container,
        )
        self.assertEqual(identity, self.identity)
        self.assertEqual(identity["container"], self.identity["container"])

    def test_identity_container_schema_stays_exact(self) -> None:
        # A stored record is validated against exactly the identity keys.
        for extra in ({"format_warnings": ["note"]}, {"source_format": "cso"}, {"label": "x"}):
            invalid = dict(self.identity)
            invalid["container"] = {**self.identity["container"], **extra}
            with self.assertRaisesRegex(package_cache.PackageCacheError, "container metadata"):
                package_cache.validate_title_input_identity(invalid)
        # The builder keeps only the identity keys, so a missing one is still refused.
        incomplete = {
            key: value for key, value in self.identity["container"].items() if key != "volume_id"
        }
        with self.assertRaisesRegex(package_cache.PackageCacheError, "container metadata"):
            package_cache.build_title_input_identity(
                manifest={"id": "synthetic-cache-test", "schema_version": 1},
                executable_name="EBOOT.BIN",
                executable_sha256="2" * 64,
                modules=[],
                container={**incomplete, "source_format": "cso"},
            )

    def test_native_build_report_byte_ceiling_matches_python(self) -> None:
        header = (ROOT / "src/core/nk_title_manifest.h").read_text(
            encoding="utf-8"
        )
        match = re.search(
            r"(?m)^\s*#\s*define\s+NK_BUILD_REPORT_MAX_BYTES\s+\(\s*(\d+)\s*\*\s*1024\s*\*\s*1024\s*\)\s*$",
            header,
        )
        self.assertIsNotNone(match)
        assert match is not None
        native_limit = int(match.group(1)) * 1024 * 1024
        self.assertEqual(native_limit, package_cache.MAX_BUILD_REPORT_JSON_BYTES)

    def test_package_epochs_follow_the_cpustate_abi_version(self) -> None:
        """A CpuState layout change must bump both package-layer epochs, in Python and in the
        native validator header, and the table must know the current layout version."""
        recomp = (ROOT / "src/rt/recomp.h").read_text(encoding="utf-8")
        version = re.search(r"(?m)^#define SR_CPUSTATE_ABI_VERSION (\d+)u$", recomp)
        self.assertIsNotNone(version)
        assert version is not None
        cpustate_version = int(version.group(1))
        self.assertEqual(max(package_cache.CPUSTATE_ABI_EPOCHS), cpustate_version)
        self.assertEqual(
            package_cache.CPUSTATE_ABI_EPOCHS[cpustate_version],
            (package_cache.GENERATED_CODE_ABI_EPOCH, package_cache.RUNTIME_ABI_EPOCH),
        )
        self.assertIn(package_cache.RUNTIME_ABI_EPOCH, package_cache.RUNTIME_ABI_COMPATIBILITY)
        # A layout change is never a compatible runtime change: the older epoch may not serve the
        # current one.
        for older in range(1, package_cache.RUNTIME_ABI_EPOCH):
            self.assertFalse(package_cache.runtime_abi_compatible(older, package_cache.RUNTIME_ABI_EPOCH))
        import codegen
        self.assertEqual(codegen.CPU_STATE_ABI_VERSION, cpustate_version)
        header = (ROOT / "src/core/nk_title_manifest.h").read_text(encoding="utf-8")
        for macro, expected in (
            ("NK_AOT_GENERATED_CODE_ABI_EPOCH", package_cache.GENERATED_CODE_ABI_EPOCH),
            ("NK_AOT_RUNTIME_ABI_EPOCH", package_cache.RUNTIME_ABI_EPOCH),
        ):
            match = re.search(rf"(?m)^#define {macro} (\d+)$", header)
            self.assertIsNotNone(match, macro)
            assert match is not None
            self.assertEqual(int(match.group(1)), expected, macro)

    def key(self, **overrides):
        values = {
            "input_hashes": self.inputs,
            "title_input_identity": self.identity,
            "codegen_options": {"profile": "none", "funcs_per_chunk": 2000},
            "analyzer_sha256": "3" * 64,
            "codegen_sha256": "4" * 64,
            "compiler": "gcc:test",
            "target": "x86_64-test",
            "runtime_source_digest": "5" * 64,
            "compile_flags": "-O0",
            "link_flags": "-lm",
        }
        values.update(overrides)
        return package_cache.build_cache_key(**values)

    def _new_package_dir(self, name: str) -> tuple[Path, dict, dict]:
        """Create a package holding everything except its report and manifest.

        Returns the package directory, the cache key the caller must pass to
        validate_package_cache(), and the cache metadata both package.json and
        build-report.json must carry.
        """
        package_dir = self.root / name
        package_dir.mkdir()
        executable = package_dir / "synthetic.exe"
        image = package_dir / "synthetic_image.bin"
        generated = package_dir / "synthetic_recomp.o"
        executable.write_bytes(b"native")
        image.write_bytes(b"image")
        generated.write_bytes(b"object")
        key = self.key()
        cache = package_cache.cache_metadata(
            key, {"profile": "none", "funcs_per_chunk": 2000}
        )
        package = {
            "format": "nakagawa-aot-package",
            "schema_version": 2,
            "title": {
                "id": self.identity["manifest"]["id"],
                "manifest_sha256": self.inputs["manifest"]["sha256"],
            },
            "title_input_identity": self.identity,
            "cache": cache,
            "inputs": self.inputs,
            "executable": {
                "path": executable.name,
                "sha256": package_cache.sha256_file(executable),
            },
            "generated_objects": [{
                "path": generated.name,
                "sha256": package_cache.sha256_file(generated),
            }],
        }
        (package_dir / "package.json").write_text(
            package_cache.canonical_json(package), encoding="utf-8"
        )
        return package_dir, key, cache

    def test_retail_input_identity_cannot_be_written_inside_checkout(self) -> None:
        with self.assertRaisesRegex(
            title_codegen_plan.PackageRouteError, "per-user data root"
        ):
            title_codegen_plan._ensure_private_identity_output(
                {"kind": "retail"}, ROOT / "build" / "local-package"
            )
        title_codegen_plan._ensure_private_identity_output(
            {"kind": "synthetic"}, ROOT / "build" / "synthetic-package"
        )

    def test_cache_decision_names_each_invalidation_tier(self) -> None:
        current = self.key()
        self.assertEqual(package_cache.compare_cache_keys(current, current).action, "reuse")

        changed_inputs = dict(self.inputs)
        changed_inputs["executable"] = {"sha256": "6" * 64}
        executable_change = package_cache.compare_cache_keys(
            current, self.key(input_hashes=changed_inputs)
        )
        self.assertEqual(executable_change.action, "aot-regenerate")
        self.assertIn("aot:executable_sha256", executable_change.reasons)

        changed_module = {"name": "fixture.prx", "sha256": "6" * 64}
        changed_modules = [changed_module]
        changed_module_identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=changed_modules,
            disc_id="TEST00001",
            region="TEST",
            disc_version="1.00",
            param_sfo={"DISC_ID": "TEST00001", "DISC_VERSION": "1.00"},
            container=self.identity["container"],
        )
        changed_module_inputs = dict(self.inputs, modules=[{
            "name": "fixture.prx", "load_address": "0x08810000", "sha256": "6" * 64,
        }])
        module_change = package_cache.compare_cache_keys(
            current,
            self.key(
                input_hashes=changed_module_inputs,
                title_input_identity=changed_module_identity,
            ),
        )
        self.assertEqual(module_change.action, "aot-regenerate")
        self.assertIn("aot:modules_sha256", module_change.reasons)
        self.assertIn("aot:title_input_identity_sha256", module_change.reasons)
        self.assertEqual(
            package_cache.title_input_identity_changes(self.identity, changed_module_identity),
            ("module fixture.prx changed",),
        )

        options_change = package_cache.compare_cache_keys(
            current, self.key(codegen_options={"profile": "none", "funcs_per_chunk": 1})
        )
        self.assertEqual(options_change.action, "aot-regenerate")
        self.assertIn("aot:codegen_options_sha256", options_change.reasons)

        analyzer_change = package_cache.compare_cache_keys(
            current, self.key(analyzer_sha256="7" * 64)
        )
        self.assertEqual(analyzer_change.action, "aot-regenerate")
        self.assertIn("aot:analyzer_sha256", analyzer_change.reasons)

        abi_change = package_cache.compare_cache_keys(
            current, self.key(generated_code_abi_epoch=package_cache.GENERATED_CODE_ABI_EPOCH + 1)
        )
        self.assertEqual(abi_change.action, "aot-regenerate")
        self.assertIn("aot:generated_code_abi_epoch", abi_change.reasons)

        compiler_change = package_cache.compare_cache_keys(
            current, self.key(compiler="gcc:other")
        )
        self.assertEqual(compiler_change.action, "native-recompile")
        self.assertTrue(compiler_change.generated_c_reusable)
        self.assertFalse(compiler_change.native_objects_reusable)
        self.assertIn("native:compiler_identity", compiler_change.reasons)

        runtime_change = package_cache.compare_cache_keys(
            current, self.key(runtime_source_digest="8" * 64)
        )
        self.assertEqual(runtime_change.action, "native-recompile")
        self.assertIn("native:runtime_source_digest", runtime_change.reasons)

        trace_change = package_cache.compare_cache_keys(
            current,
            self.key(compile_flags=package_cache.native_compile_flags(
                environment={"TRACE": "1"}
            )),
        )
        self.assertEqual(trace_change.action, "native-recompile")
        public_safe_change = package_cache.compare_cache_keys(
            current,
            self.key(compile_flags=package_cache.native_compile_flags(public_safe=True)),
        )
        self.assertEqual(public_safe_change.action, "native-recompile")

        this_epoch = package_cache.RUNTIME_ABI_EPOCH
        runtime_next = self.key(runtime_abi_epoch=this_epoch + 1)
        self.assertEqual(
            package_cache.compare_cache_keys(current, runtime_next).action,
            "aot-regenerate",
        )
        with mock.patch.dict(
            package_cache.RUNTIME_ABI_COMPATIBILITY,
            {this_epoch: frozenset({this_epoch, this_epoch + 1})},
            clear=True,
        ):
            compatible = package_cache.compare_cache_keys(current, runtime_next)
        self.assertEqual(compatible.action, "native-recompile")
        self.assertTrue(compatible.generated_c_reusable)
        self.assertIn("aot:runtime_abi_epoch", compatible.reasons)

    def test_native_key_digests_path_bearing_flags(self) -> None:
        unc_root = "\\" * 2 + "fixture-host"
        for local in ("C:/synthetic-fixture/include", "/synthetic-fixture/include",
                      rf"{unc_root}\synthetic-fixture\include"):
            with self.subTest(path=local):
                compile_flags = f'-O2 -I"{local}"'
                link_flags = f'-Wl,-rpath,"{local}"'
                key = self.key(compile_flags=compile_flags, link_flags=link_flags)
                self.assertNotIn("synthetic-fixture", json.dumps(key))
                self.assertEqual(
                    key["native"]["components"]["compile_flags"],
                    "sha256:" + package_cache.sha256_bytes(compile_flags.encode()),
                )
                for field in ("compile_flags", "link_flags"):
                    changed = {"compile_flags": compile_flags, "link_flags": link_flags}
                    changed[field] += " -g"
                    decision = package_cache.compare_cache_keys(key, self.key(**changed))
                    self.assertTrue(decision.generated_c_reusable)
                    self.assertIn(f"native:{field}", decision.reasons)

    def test_a_host_key_is_unchanged_without_an_android_sdl3_library(self) -> None:
        """#3967: the SDL3 component is added only for an Android build, so a host key keeps
        its components and both digests byte for byte. The digests are pinned from the key
        before #3967, with the epochs given so that a later epoch bump does not move them."""
        values: dict[str, Any] = {
            "input_hashes": self.inputs,
            "title_input_identity": None,
            "codegen_options": {"profile": "none", "funcs_per_chunk": 2000},
            "analyzer_sha256": "3" * 64,
            "codegen_sha256": "4" * 64,
            "compiler": "gcc:test",
            "target": "x86_64-test",
            "runtime_source_digest": "5" * 64,
            "compile_flags": "-O0",
            "link_flags": "-lm",
            "analyzer_codegen_epoch": "analyzer-codegen-v1",
            "generated_code_abi_epoch": 3,
            "runtime_abi_epoch": 2,
        }
        key = package_cache.build_cache_key(**values)
        self.assertEqual(key["aot"]["digest"],
                         "37eeb1f45616bb77b668e532d5fd5059c9aea0aa27ffd8bd6d4ff0cce066c384")
        self.assertEqual(key["native"]["digest"],
                         "ff945bb764288a822a7861b8383306081125524aaca70ea533039b7f8594b5b3")
        self.assertEqual(sorted(key["native"]["components"]), [
            "compile_flags", "compiler_identity", "compiler_target", "generated_code_digest",
            "link_flags", "runtime_abi_epoch", "runtime_source_digest",
        ])
        self.assertEqual(package_cache.build_cache_key(**values, sdl3_library_sha256=None), key)

    def test_the_android_sdl3_library_is_a_native_component(self) -> None:
        """#3967: an Android package links the APK's libSDL3.so, so another library relinks
        it (generated C is reused), and an Android key from before the component is never
        reused."""
        libraries = []
        for name, data in (("first", b"\x7fELF synthetic SDL3 one"),
                           ("second", b"\x7fELF synthetic SDL3 two")):
            folder = self.root / name
            folder.mkdir()
            (folder / "libSDL3.so").write_bytes(data)
            libraries.append(folder)
        digests = [
            package_cache.android_sdl3_library_sha256(
                {"ANDROID_SDL3_LIBDIR": str(folder)}, target="android")
            for folder in libraries
        ]
        self.assertEqual(digests, [package_cache.sha256_file(folder / "libSDL3.so")
                                   for folder in libraries])
        # A host build links no APK library, whatever the environment names.
        self.assertIsNone(package_cache.android_sdl3_library_sha256(
            {"ANDROID_SDL3_LIBDIR": str(libraries[0])}, target="host"))
        for environment in ({}, {"ANDROID_SDL3_LIBDIR": ""},
                            {"ANDROID_SDL3_LIBDIR": str(self.root / "no-such-folder")}):
            with self.subTest(environment=environment), \
                    self.assertRaisesRegex(package_cache.PackageCacheError, "ANDROID_SDL3_LIBDIR"):
                package_cache.android_sdl3_library_sha256(environment, target="android")

        android = "aarch64-unknown-linux-android29"
        first = self.key(target=android, sdl3_library_sha256=digests[0])
        second = self.key(target=android, sdl3_library_sha256=digests[1])
        self.assertEqual(first["native"]["components"]["sdl3_library_sha256"], digests[0])
        self.assertEqual(first["aot"], second["aot"])
        self.assertNotEqual(first["native"]["digest"], second["native"]["digest"])
        self.assertEqual(package_cache.compare_cache_keys(first, first).action, "reuse")
        changed = package_cache.compare_cache_keys(first, second)
        self.assertEqual(changed.action, "native-recompile")
        self.assertTrue(changed.generated_c_reusable)
        self.assertEqual(changed.reasons, ("native:sdl3_library_sha256",))
        # An Android package built before the component names no library: it is relinked.
        older = self.key(target=android)
        self.assertNotIn("sdl3_library_sha256", older["native"]["components"])
        for previous, current in ((older, first), (first, older)):
            decision = package_cache.compare_cache_keys(previous, current)
            self.assertEqual(decision.action, "native-recompile")
            self.assertEqual(decision.reasons, ("native:sdl3_library_sha256",))
        # Two host keys carry no component and are still reused.
        self.assertNotIn("sdl3_library_sha256", self.key()["native"]["components"])
        self.assertEqual(package_cache.compare_cache_keys(self.key(), self.key()).action, "reuse")
        for malformed in ("", "A" * 64, "a" * 63, "g" * 64, 64):
            with self.subTest(malformed=malformed), \
                    self.assertRaisesRegex(package_cache.PackageCacheError, "sdl3_library_sha256"):
                self.key(target=android, sdl3_library_sha256=malformed)

    def test_title_input_identity_binds_source_media_revisions(self) -> None:
        source_media = {
            "executable": {
                "path": "PSP_GAME/SYSDIR/EBOOT.BIN",
                "sha256": "6" * 64,
            },
            "modules": [{
                "name": "fixture.prx",
                "path": "PSP_GAME/USRDIR/fixture.prx",
                "sha256": "7" * 64,
            }],
        }
        original = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[{"name": "fixture.prx", "sha256": "3" * 64}],
            source_media=source_media,
        )
        self.assertEqual(package_cache.validate_title_input_identity(original), original)
        changed_source = dict(source_media)
        changed_source["executable"] = {
            "path": "PSP_GAME/SYSDIR/EBOOT.BIN",
            "sha256": "8" * 64,
        }
        changed = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[{"name": "fixture.prx", "sha256": "3" * 64}],
            source_media=changed_source,
        )
        self.assertIn(
            "source executable changed",
            package_cache.title_input_identity_changes(original, changed),
        )
        invalid = dict(original)
        invalid["source_media"] = {
            "executable": {
                "path": "PSP_GAME/SYSDIR/../EBOOT.BIN",
                "sha256": "6" * 64,
            },
            "modules": [],
        }
        with self.assertRaisesRegex(package_cache.PackageCacheError, "source executable path"):
            package_cache.validate_title_input_identity(invalid)

    def test_source_iso_paths_match_native_validator_table(self) -> None:
        native_test = (ROOT / "tests/native/test_player_state.c").read_text(
            encoding="utf-8"
        )
        table = re.search(
            r"(?ms)^\s*\} source_iso_path_cases\[\] = \{(?P<cases>.*?)^\};",
            native_test,
        )
        self.assertIsNotNone(table)
        assert table is not None
        cases = re.findall(
            r'^\s*\{"((?:\\.|[^"\\])*)",\s*(true|false)\},?\s*$',
            table.group("cases"),
            re.MULTILINE,
        )
        self.assertGreaterEqual(len(cases), 20)
        for encoded_path, expected_text in cases:
            with self.subTest(path=encoded_path):
                path = ast.literal_eval(f'"{encoded_path}"')
                expected_valid = expected_text == "true"
                if expected_valid:
                    self.assertEqual(
                        package_cache._validate_source_iso_path(path, "test"), path
                    )
                else:
                    with self.assertRaises(package_cache.PackageCacheError):
                        package_cache._validate_source_iso_path(path, "test")

    def test_cache_key_names_the_exact_app_identity(self) -> None:
        # A renamed build (#3395) compiles its display name into every window caption and two
        # names may share one application ID, so one package folder: the native key tells the
        # exact pairs apart, and a default build's key stays what it was.
        default = package_cache.native_compile_flags(environment={})
        self.assertNotIn("APP_IDENTITY", default)
        self.assertEqual(
            package_cache.native_compile_flags(environment={"NK_APP_NAME": "", "NK_APP_ID": ""}),
            default,
        )
        spaced = package_cache.native_compile_flags(
            environment={"NK_APP_NAME": "Example Port", "NK_APP_ID": "Example.Port"}
        )
        underscored = package_cache.native_compile_flags(
            environment={"NK_APP_NAME": "Example_Port", "NK_APP_ID": "Example.Port"}
        )
        self.assertEqual(len({default, spaced, underscored}), 3)
        renamed = package_cache.compare_cache_keys(
            self.key(compile_flags=underscored), self.key(compile_flags=spaced)
        )
        self.assertEqual(renamed.action, "native-recompile")
        self.assertIn("native:compile_flags", renamed.reasons)
        self.assertTrue(renamed.generated_c_reusable)
        self.assertEqual(
            package_cache.compare_cache_keys(
                self.key(compile_flags=default), self.key(compile_flags=spaced)
            ).action,
            "native-recompile",
        )

        # The CLI's own key (what its reuse branch compares with the package already in the
        # one destination the shared application ID gives both names): the second name is
        # never "reuse".
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text("{}", encoding="utf-8")
        manifest = {"modules": [], "executable": {"base": 0x08804000, "entry": 0x08804000}}
        identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[],
        )

        def cli_key(name: str):
            with mock.patch.dict(os.environ, {"NK_APP_NAME": name, "NK_APP_ID": "Example.Port"}):
                return nk_cli._current_package_cache_key(
                    manifest, manifest_path, "2" * 64, None, None, identity
                )

        built, current = cli_key("Example Port"), cli_key("Example_Port")
        self.assertEqual(package_cache.compare_cache_keys(built, built).action, "reuse")
        self.assertEqual(package_cache.compare_cache_keys(built, current).action, "native-recompile")

    def _sdl3_ttf_keys(self, environment: dict[str, str]) -> tuple[Any, Any]:
        """The package key as the CLI and as the planner derive it, in ``environment``."""
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text("{}", encoding="utf-8")
        manifest = {"modules": [], "executable": {"base": 0x08804000, "entry": 0x08804000}}
        identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN", executable_sha256="2" * 64, modules=[],
        )
        plan = {"environment": {"GAME_BASE": "0x08804000", "GAME_ENTRY": "0x08804000",
                                "TITLE_EXTRA_SPANS": ""}, "codegen_profile": "none"}
        with mock.patch.dict(os.environ, environment), \
                mock.patch.object(package_cache, "android_sdl3_library_sha256", return_value="3" * 64), \
                mock.patch.object(package_cache, "compiler_identity", return_value="synthetic"), \
                mock.patch.object(package_cache, "compiler_target", return_value="synthetic"):
            cli = nk_cli._current_package_cache_key(
                manifest, manifest_path, "2" * 64, None, None, identity, target="android")
            planner, _options, _tools = title_codegen_plan._cache_key_for_build(
                input_hashes={"manifest": {"sha256": package_cache.sha256_file(manifest_path)},
                              "executable": {"sha256": "2" * 64}, "modules": [], "psp_header": None},
                title_input_identity=identity, plan=plan, selected_optional=set(),
                funcs_per_chunk=2000, compiler_name="clang", target="android")
        return cli, planner

    def test_a_package_is_built_anew_once_sdl3_ttf_is_installed(self) -> None:
        # #5959: a package built without SDL3_ttf has no text in its pause menu, and was reused
        # after SDL3_ttf was installed.
        deps = self.root / "deps"
        environment = {"ANDROID_SDL3_INCLUDE": (deps / "SDL" / "include").as_posix()}
        with mock.patch.dict(os.environ):
            os.environ.pop("ANDROID_SDL3_TTF_INCLUDE", None)
            without, planner = self._sdl3_ttf_keys(environment)
            self.assertEqual(without, planner)
            headers = deps / "SDL_ttf" / "include" / "SDL3_ttf"
            headers.mkdir(parents=True)
            (headers / "SDL_ttf.h").write_text("", encoding="utf-8")
            self.assertEqual(self._sdl3_ttf_keys(environment)[0], without, "Make needs both headers")
            (headers / "SDL_textengine.h").write_text("", encoding="utf-8")
            built, planner = self._sdl3_ttf_keys(environment)
            self.assertEqual(built, planner)
            named = {**environment, "ANDROID_SDL3_TTF_INCLUDE": (deps / "none").as_posix()}
            self.assertEqual(self._sdl3_ttf_keys(named)[0], without)
        decision = package_cache.compare_cache_keys(without, built)
        self.assertEqual(decision.reasons, ("native:compile_flags",))
        self.assertTrue(decision.generated_c_reusable)
        # A build without SDL3_ttf keeps the flags, and so the key, that it had.
        self.assertEqual(package_cache.native_compile_flags(environment={}, sdl3_ttf=False),
                         package_cache.native_compile_flags(environment={}))

    def test_sdl3_ttf_is_found_where_make_finds_it(self) -> None:
        if os.name != "nt":
            for status in (0, 1):
                tool = self.root / f"tools-{status}" / "pkg-config"
                tool.parent.mkdir()
                tool.write_text(f'#!/bin/sh\n[ "$*" = "--exists sdl3-ttf" ] && exit {status}\nexit 3\n',
                                encoding="utf-8")
                tool.chmod(0o755)
                self.assertEqual(package_cache.sdl3_ttf_available(
                    {"PATH": str(tool.parent)}, target="host"), status == 0)
            self.assertFalse(package_cache.sdl3_ttf_available({"PATH": str(self.root)}, target="host"))
        # The rule on Windows, which reads the SDL3 folder that Make uses.
        sdl3 = self.root / "SDL3 folder"
        for part in ("include/SDL3/SDL.h", "lib/libSDL3.dll.a", "include/SDL3_ttf/SDL_ttf.h",
                     "lib/libSDL3_ttf.dll.a"):
            (sdl3 / part).parent.mkdir(parents=True, exist_ok=True)
            (sdl3 / part).write_bytes(b"")
        environment = {**os.environ, "SDL3_DIR": str(sdl3)}
        self.assertFalse(package_cache._windows_sdl3_ttf_available(environment))
        (sdl3 / "bin").mkdir()
        (sdl3 / "bin" / "SDL3_ttf.dll").write_bytes(b"")
        self.assertTrue(package_cache._windows_sdl3_ttf_available(environment))
        self.assertFalse(package_cache._windows_sdl3_ttf_available(
            {**environment, "SDL3_DIR": str(self.root / "missing")}))

    def test_both_spellings_of_the_default_identity_share_one_key(self) -> None:
        # Nakagawa Recomp's own name and ID, spelled out, are the default build
        # (build_profile.app_identity), so the package built with neither set is reused.
        upstream = build_profile.default_app_identity()
        spelled = {"NK_APP_NAME": upstream.name, "NK_APP_ID": upstream.user_model_id}
        default = package_cache.native_compile_flags(environment={})
        self.assertEqual(package_cache.native_compile_flags(environment=spelled), default)
        # One differing letter is a renamed pair, or a refused one: never the default's key.
        for name, app_id in ((upstream.name, upstream.user_model_id + "2"),
                             (upstream.name.lower(), upstream.user_model_id)):
            with self.subTest(name=name, app_id=app_id):
                self.assertNotEqual(
                    package_cache.native_compile_flags(environment={"NK_APP_NAME": name, "NK_APP_ID": app_id}),
                    default,
                )

        manifest_path = self.root / "manifest.json"
        manifest_path.write_text("{}", encoding="utf-8")
        manifest = {"modules": [], "executable": {"base": 0x08804000, "entry": 0x08804000}}
        identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[],
        )

        def cli_key(environment: dict[str, str]):
            with mock.patch.dict(os.environ, environment):
                for unset in {"NK_APP_NAME", "NK_APP_ID"} - set(environment):
                    os.environ.pop(unset, None)
                return nk_cli._current_package_cache_key(
                    manifest, manifest_path, "2" * 64, None, None, identity
                )

        decision = package_cache.compare_cache_keys(cli_key({}), cli_key(spelled))
        self.assertEqual(decision.action, "reuse", decision.reasons)

    def test_cache_key_differs_by_public_safe_mode(self) -> None:
        key_public = self.key(compile_flags=package_cache.native_compile_flags(public_safe=True))
        key_private = self.key(compile_flags=package_cache.native_compile_flags(public_safe=False))
        self.assertNotEqual(key_public["native"]["digest"], key_private["native"]["digest"])
        decision = package_cache.compare_cache_keys(key_public, key_private)
        self.assertEqual(decision.action, "native-recompile")
        self.assertIn("native:compile_flags", decision.reasons)
        self.assertTrue(decision.generated_c_reusable)

        manifest_path = self.root / "manifest.json"
        manifest_path.write_text("{}", encoding="utf-8")
        manifest = {"modules": [], "executable": {"base": 0x08804000, "entry": 0x08804000}}
        cli_key_pub = nk_cli._current_package_cache_key(
            manifest,
            manifest_path,
            "2" * 64,
            None,
            None,
            package_cache.build_title_input_identity(
                manifest={"id": "synthetic-cache-test", "schema_version": 1},
                executable_name="EBOOT.BIN",
                executable_sha256="2" * 64,
                modules=[],
            ),
            public_safe=True,
        )
        cli_key_priv = nk_cli._current_package_cache_key(
            manifest,
            manifest_path,
            "2" * 64,
            None,
            None,
            package_cache.build_title_input_identity(
                manifest={"id": "synthetic-cache-test", "schema_version": 1},
                executable_name="EBOOT.BIN",
                executable_sha256="2" * 64,
                modules=[],
            ),
            public_safe=False,
        )
        self.assertNotEqual(
            cli_key_pub["native"]["digest"],
            cli_key_priv["native"]["digest"],
        )

    def test_completion_manifest_rejects_interruption_and_corruption(self) -> None:
        package_dir = self.root / "package"
        package_dir.mkdir()
        executable = package_dir / "synthetic.exe"
        image = package_dir / "synthetic_image.bin"
        generated = package_dir / "synthetic_recomp.o"
        executable.write_bytes(b"native")
        image.write_bytes(b"image")
        generated.write_bytes(b"object")
        key = self.key()
        cache = package_cache.cache_metadata(
            key, {"profile": "none", "funcs_per_chunk": 2000}
        )
        package = {
            "format": "nakagawa-aot-package",
            "schema_version": 2,
            "title": {
                "id": self.identity["manifest"]["id"],
                "manifest_sha256": self.inputs["manifest"]["sha256"],
            },
            "title_input_identity": self.identity,
            "cache": cache,
            "inputs": self.inputs,
            "executable": {
                "path": executable.name,
                "sha256": package_cache.sha256_file(executable),
            },
            "generated_objects": [{
                "path": generated.name,
                "sha256": package_cache.sha256_file(generated),
            }],
        }
        (package_dir / "package.json").write_text(
            package_cache.canonical_json(package), encoding="utf-8"
        )
        (package_dir / "build-report.json").write_text(
            package_cache.canonical_json({"cache": cache}), encoding="utf-8"
        )
        package_cache.write_completion_manifest(package_dir, key)
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)
        user_root = self.root / "user-data"
        published = user_root / "packages" / "TEST00001"
        shutil.copytree(package_dir, published)
        package_cache.write_local_title_input_identity(user_root, self.identity)
        report = Report(self.root, "products")
        check_runtime_package_cache(
            report,
            user_root,
            "TEST00001",
            self.key(compiler="gcc:other"),
        )
        self.assertTrue(any(result.detail and "native:compiler_identity" in result.detail
                            for result in report.results))

        changed_identity = dict(self.identity)
        changed_identity["main_executable"] = {
            "name": "EBOOT.BIN", "sha256": "9" * 64,
        }
        package_cache.write_local_title_input_identity(user_root, changed_identity)
        mismatch_report = Report(self.root, "products")
        check_runtime_package_cache(mismatch_report, user_root, "TEST00001")
        mismatch = next(
            item for item in mismatch_report.results
            if item.code == "RUNTIME_PACKAGE_CACHE"
        )
        self.assertEqual(mismatch.status, "FAIL")
        self.assertIn("main executable changed", mismatch.detail or "")
        self.assertIn("built from different local inputs", mismatch.detail or "")

        completion_path = package_dir / package_cache.COMPLETION_MANIFEST
        completion = json.loads(completion_path.read_text(encoding="utf-8"))
        completion["artifacts"][0]["sha256"] = "0" * 64
        completion_path.write_text(
            package_cache.canonical_json(completion), encoding="utf-8"
        )
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("digest mismatch", reason)

        completion_path.unlink()
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("missing", reason)

        interrupted = self.root / "interrupted"
        interrupted.mkdir()
        (interrupted / "package.json").write_text("{}", encoding="utf-8")
        valid, reason = package_cache.validate_package_cache(interrupted, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("unreadable", reason)

    def _completed_package(self, name: str, *, enhanced: bool = False) -> tuple[Path, dict]:
        """A complete synthetic AOT package: executable, runtime image, one generated object, one nested asset."""
        package_dir = self.root / name
        package_dir.mkdir()
        executable = package_dir / "synthetic.exe"
        image = package_dir / "synthetic_image.bin"
        generated = package_dir / "synthetic_recomp.o"
        executable.write_bytes(b"native")
        image.write_bytes(b"image" * 4096)
        generated.write_bytes(b"object")
        (package_dir / "assets").mkdir()
        (package_dir / "assets" / "nested.bin").write_bytes(b"nested")
        options = {"profile": "none", "funcs_per_chunk": 2000}
        if enhanced:
            options["enhancement_package_id"] = "hd"
        key = self.key(codegen_options=options)
        cache = package_cache.cache_metadata(key, options)
        package = {
            "format": "nakagawa-aot-package",
            "schema_version": 2,
            "title": {
                "id": self.identity["manifest"]["id"],
                "manifest_sha256": self.inputs["manifest"]["sha256"],
            },
            "title_input_identity": self.identity,
            "cache": cache,
            "inputs": self.inputs,
            "executable": {
                "path": executable.name,
                "sha256": package_cache.sha256_file(executable),
            },
            "generated_objects": [{
                "path": generated.name,
                "sha256": package_cache.sha256_file(generated),
            }],
        }
        (package_dir / "package.json").write_text(
            package_cache.canonical_json(package), encoding="utf-8"
        )
        (package_dir / "build-report.json").write_text(
            package_cache.canonical_json({"cache": cache}), encoding="utf-8"
        )
        package_cache.write_completion_manifest(package_dir, key)
        return package_dir, key

    def installed_package(self, root: Path, folder: Path, marker: str, *,
                          disc="ABCD12345", enhanced=False) -> None:
        folder.parent.mkdir(parents=True, exist_ok=True)
        with mock.patch.dict(self.identity["disc"], id=disc), \
                mock.patch.dict(self.identity["param_sfo"], DISC_ID=disc):
            package_cache.write_local_title_input_identity(root, self.identity)
            _, key = self._completed_package(str(folder), enhanced=enhanced)
            (folder / "marker").write_text(marker, encoding="ascii")
            package_cache.write_completion_manifest(folder, key)

    def test_package_and_completion_manifest_must_name_the_same_cache_key(self) -> None:
        # #3659: the completion manifest's key was checked only against an optional caller key,
        # so it could name another build's key than package.json without invalidating the package.
        package_dir, key = self._completed_package("disagreeing-keys")
        valid, reason = package_cache.validate_package_cache(package_dir)
        self.assertTrue(valid, reason)
        other = self.key(compiler="gcc:other")
        self.assertNotEqual(other, key)
        # Both manifests agree, so only the caller-key guard can refuse a caller that wants another key.
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=other)
        self.assertFalse(valid)
        self.assertEqual(reason, "package cache key does not match the expected key")
        package_cache.write_completion_manifest(package_dir, other)
        for expected in (None, other):
            with self.subTest(expected_key="none" if expected is None else "completion manifest's"):
                valid, reason = package_cache.validate_package_cache(package_dir, expected_key=expected)
                self.assertFalse(valid)
                self.assertIn("key", reason)

    def test_completion_validation_reads_each_artifact_once_and_keeps_the_set_check(self) -> None:
        # Fast path: the artifact-set check enumerates paths and reads no bytes.
        # Slow path: the digest-bearing writer enumeration must describe the same
        # path set on every layout, and validation must still accept or refuse
        # the package exactly as the set check always did.
        package_dir, key = self._completed_package("reads-once")
        image = package_dir / "synthetic_image.bin"

        real_sha256 = package_cache.sha256_file
        hashed: list[str] = []

        def recording(path):
            hashed.append(Path(path).name)
            return real_sha256(path)

        with mock.patch.object(package_cache, "sha256_file", side_effect=recording):
            valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)
        # Listed artifacts are read once each, by the completion check's own loop.
        # The set check no longer reads them a second time.
        self.assertEqual(hashed.count("synthetic_image.bin"), 1)
        self.assertEqual(hashed.count("nested.bin"), 1)
        self.assertEqual(hashed.count("package.json"), 1)
        # The executable and the generated object are digested once per validation:
        # the package-level check computes the digest and the completion check reuses it.
        self.assertEqual(hashed.count("synthetic.exe"), 1)
        self.assertEqual(hashed.count("synthetic_recomp.o"), 1)

        extra = package_dir / "late_extra.bin"
        extra.write_bytes(b"unlisted" * 1024)
        hashed.clear()
        with mock.patch.object(package_cache, "sha256_file", side_effect=recording):
            valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("artifact set does not match", reason)
        # An unlisted file is refused by its path alone; its bytes are never read.
        self.assertNotIn("late_extra.bin", hashed)
        extra.unlink()

        def paths_fast(directory: Path) -> set[str]:
            return {
                package_cache._safe_relative(relative)
                for relative, _ in package_cache._artifact_candidates(directory)
            }

        def paths_slow(directory: Path) -> set[str]:
            return {record["path"] for record in package_cache._artifact_records(directory)}

        nested_dir = package_dir / "deep" / "er"
        nested_dir.mkdir(parents=True)
        (nested_dir / "leaf.bin").write_bytes(b"leaf")
        (package_dir / "empty_dir").mkdir()
        self.assertIn("deep/er/leaf.bin", paths_fast(package_dir))
        self.assertEqual(paths_fast(package_dir), paths_slow(package_dir), "with-deep-leaf")
        (nested_dir / "leaf.bin").unlink()
        self.assertNotIn("deep/er/leaf.bin", paths_fast(package_dir))
        self.assertEqual(paths_fast(package_dir), paths_slow(package_dir), "after-leaf-removed")

        link = package_dir / "linked.bin"
        try:
            os.symlink(image, link)
        except (OSError, NotImplementedError):
            self.skipTest("symbolic links are unavailable on this host")
        for enumerate_paths in (paths_fast, paths_slow):
            with self.assertRaisesRegex(package_cache.PackageCacheError, "symlink artifact"):
                enumerate_paths(package_dir)
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("symlink artifact", reason)
        link.unlink()

    def test_shared_digests_still_refuse_each_disagreeing_record(self) -> None:
        # The package-level check digests the executable and each generated object
        # once, and the completion check reuses that digest. Each disagreeing record
        # must still be refused with its own named reason, and each record that
        # agrees must still be accepted.
        package_dir, key = self._completed_package("shared-digest")
        manifest_path = package_dir / package_cache.COMPLETION_MANIFEST
        package_path = package_dir / "package.json"
        manifest_bytes = manifest_path.read_bytes()
        package_bytes = package_path.read_bytes()

        def completion_record_disagrees(name: str) -> None:
            document = json.loads(manifest_bytes.decode("utf-8"))
            for record in document["artifacts"]:
                if record["path"] == name:
                    record["sha256"] = "0" * 64
            manifest_path.write_text(package_cache.canonical_json(document), encoding="utf-8")

        for name in ("synthetic.exe", "synthetic_recomp.o"):
            completion_record_disagrees(name)
            valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
            self.assertFalse(valid, name)
            self.assertEqual(reason, f"completion artifact digest mismatch: {name}")
            manifest_path.write_bytes(manifest_bytes)

        document = json.loads(package_bytes.decode("utf-8"))
        document["executable"]["sha256"] = "0" * 64
        package_path.write_text(package_cache.canonical_json(document), encoding="utf-8")
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertEqual(reason, "package executable digest is stale")
        package_path.write_bytes(package_bytes)

        document = json.loads(package_bytes.decode("utf-8"))
        document["generated_objects"][0]["sha256"] = "0" * 64
        package_path.write_text(package_cache.canonical_json(document), encoding="utf-8")
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertEqual(reason, "package generated object digest is stale: synthetic_recomp.o")
        package_path.write_bytes(package_bytes)

        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)

    def test_flagship_sized_build_report_is_accepted(self) -> None:
        # A flagship build report is about 1.3 MB, past the shared 1 MiB byte
        # ceiling, so the package route rejected it with PACKAGE_BUILD_INCOMPLETE
        # even though the report was produced by this project's own planner.
        package_dir, key, cache = self._new_package_dir("flagship_report")
        report = _aot_gap_report(cache, 6000)
        size = len(report.encode("utf-8"))
        self.assertGreater(size, package_cache.MAX_CACHE_JSON_BYTES)
        self.assertLess(size, package_cache.MAX_BUILD_REPORT_JSON_BYTES)
        (package_dir / "build-report.json").write_text(report, encoding="utf-8")
        package_cache.write_completion_manifest(package_dir, key)
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)

    def test_title_scale_import_rows_fold_into_a_report_the_reader_accepts(self) -> None:
        # #3362: the member that grows is unsupported.imports, one row per importing
        # module and NID. At title scale (about 26 MB) the planner refused its own report
        # with PACKAGE_REPORT_TOO_LARGE. The report lists each distinct import once.
        limit = package_cache.MAX_BUILD_REPORT_JSON_BYTES
        rows = _per_module_import_rows(59, 2364)
        unbounded = {"cache": {}, "unsupported": {"imports": rows}}
        self.assertGreater(len(package_cache.canonical_json(unbounded).encode("utf-8")), 20 * 1024 * 1024)
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan._build_report_text(unbounded)
        self.assertEqual(caught.exception.code, "PACKAGE_REPORT_TOO_LARGE")

        listed, distinct = title_codegen_plan._fold_unsupported_imports(rows)
        self.assertEqual((len(listed), distinct), (2364, 2364))
        self.assertEqual({row["module_count"] for row in listed}, {59})
        self.assertTrue(all("module" not in row for row in listed))
        package_dir, key, cache = self._new_package_dir("title_scale_imports")
        report = {
            "cache": cache,
            "coverage": {"unsupported_import_count": len(rows),
                         "unsupported_import_distinct_count": distinct},
            "unsupported": {"imports": listed, "instructions": [], "regions": []},
        }
        text = title_codegen_plan._build_report_text(report)
        self.assertLess(len(text.encode("utf-8")), limit)
        (package_dir / "build-report.json").write_text(text, encoding="utf-8")
        package_cache.write_completion_manifest(package_dir, key)
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)

    def test_folded_imports_keep_what_the_readers_use_and_count_each_module_once(self) -> None:
        rows = _per_module_import_rows(3, 4, name="sceSyntheticName")
        rows.append(dict(rows[0]))  # the same module listing the same import twice
        rows.append({**rows[0], "module": "extra.bin", "classification": "controlled_unsupported"})
        listed, distinct = title_codegen_plan._fold_unsupported_imports(rows)
        self.assertEqual(distinct, 5)  # four NIDs, plus one NID under a second classification
        self.assertEqual(listed, sorted(listed, key=lambda row: (row["nid"], row["classification"])))
        first = listed[0]
        self.assertEqual(
            {name: first[name] for name in ("boundary", "library", "nid", "name", "classification",
                                            "status", "tracking_issue")},
            {"boundary": "PSP import main:0x00200000", "library": "main", "nid": "0x00200000",
             "name": "sceSyntheticName", "classification": "controlled_unsupported",
             "status": "in the works", "tracking_issue": None},
        )
        self.assertEqual(
            [(row["classification"], row["module_count"]) for row in listed[:2]],
            [("controlled_unsupported", 1), ("missing", 3)],
        )

    def test_folding_keeps_imports_apart_that_differ_in_library_or_name(self) -> None:
        # A NID is only unique inside its library, and a name the readers show is part of
        # what a row says, so neither may be folded into another library's or name's row.
        row = _per_module_import_rows(1, 1, name="sceSyntheticName")[0]
        rows = [
            row,
            {**row, "module": "other.bin", "library": "sceOther",
             "boundary": "PSP import sceOther:0x00200000"},
            {**row, "module": "renamed.bin", "name": "sceSyntheticRename"},
        ]
        listed, distinct = title_codegen_plan._fold_unsupported_imports(rows)
        self.assertEqual(distinct, 3)
        self.assertEqual(
            sorted((entry["library"], entry["name"], entry["module_count"]) for entry in listed),
            [("main", "sceSyntheticName", 1), ("main", "sceSyntheticRename", 1),
             ("sceOther", "sceSyntheticName", 1)],
        )

    def test_the_import_list_is_cut_at_its_cap_and_still_fits_the_reader(self) -> None:
        cap = title_codegen_plan.MAX_REPORT_IMPORT_ROWS
        rows = _per_module_import_rows(1, cap + 500, name="sceLongestSyntheticImportName" * 2)
        listed, distinct = title_codegen_plan._fold_unsupported_imports(rows)
        self.assertEqual((len(listed), distinct), (cap, cap + 500))
        self.assertEqual(listed[0]["nid"], "0x00200000")
        text = title_codegen_plan._build_report_text(
            {"unsupported": {"imports": listed, "instructions": [], "regions": []}})
        self.assertLess(len(text.encode("utf-8")), package_cache.MAX_BUILD_REPORT_JSON_BYTES // 2)

    def test_build_report_byte_ceiling_accepts_the_limit_and_rejects_one_over(self) -> None:
        limit = package_cache.MAX_BUILD_REPORT_JSON_BYTES
        package_dir, key, cache = self._new_package_dir("report_byte_ceiling")
        report_path = package_dir / "build-report.json"
        prefix = '{"cache":' + package_cache.canonical_json(cache).strip() + ',"pad":"'
        at_limit = prefix + "A" * (limit - len(prefix) - 2) + '"}'
        self.assertEqual(len(at_limit.encode("utf-8")), limit)
        report_path.write_text(at_limit, encoding="utf-8")
        package_cache.write_completion_manifest(package_dir, key)
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)  # valid data at the exact limit is accepted
        over_limit = prefix + "A" * (limit + 1 - len(prefix) - 2) + '"}'
        self.assertEqual(len(over_limit.encode("utf-8")), limit + 1)
        report_path.write_text(over_limit, encoding="utf-8")
        with self.assertRaisesRegex(
            package_cache.BoundedJsonError, "4194304-byte JSON artifact limit"
        ):
            package_cache.read_build_report_json(report_path)
        valid, reason = package_cache.validate_package_cache(package_dir)
        self.assertFalse(valid)
        self.assertIn("over the 4194304-byte JSON artifact limit", reason)

    def test_package_json_keeps_the_shared_one_mib_ceiling(self) -> None:
        # Only build-report.json may be large: package.json, the completion
        # manifest and the identity record keep the shared 1 MiB bound.
        package_dir, key, cache = self._new_package_dir("oversize_package_json")
        (package_dir / "build-report.json").write_text(
            _aot_gap_report(cache, 8), encoding="utf-8"
        )
        package_path = package_dir / "package.json"
        document = json.loads(package_path.read_text(encoding="utf-8"))
        document["pad"] = "A" * package_cache.MAX_CACHE_JSON_BYTES
        package_path.write_text(
            package_cache.canonical_json(document), encoding="utf-8"
        )
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("over the 1048576-byte JSON artifact limit", reason)

    def test_planner_refuses_a_build_report_the_package_reader_would_reject(self) -> None:
        small = {"format": "nakagawa-build-report", "schema_version": 1}
        self.assertEqual(
            title_codegen_plan._build_report_text(small),
            package_cache.canonical_json(small),
        )
        oversized = {"pad": "A" * package_cache.MAX_BUILD_REPORT_JSON_BYTES}
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan._build_report_text(oversized)
        self.assertEqual(caught.exception.code, "PACKAGE_REPORT_TOO_LARGE")
        self.assertIn("4194304-byte build report limit", str(caught.exception))

    def test_planner_refuses_a_build_report_over_the_node_ceiling(self) -> None:
        rows = [{"nid": i, "kind": "aot_gap", "site": 1} for i in range(70000)]
        report = {
            "schema": title_codegen_plan.BUILD_REPORT_FORMAT,
            "unsupported": {"imports": rows},
        }
        self.assertLess(len(title_codegen_plan.canonical_json(report).encode()), 4 * 1024 * 1024)
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan._build_report_text(report)
        self.assertEqual(caught.exception.code, "PACKAGE_REPORT_TOO_LARGE")
        self.assertIn("rejected by the package reader", str(caught.exception))

    def test_artifact_order_ignores_the_profile_stamp_hash(self) -> None:
        # A profile stamp is named by a hash over its entries, and the entries carry CFLAGS,
        # which carry the build directory. Two output roots that build the same inputs
        # therefore name the stamp differently: a hash starting with "f" sorts the stamp
        # after the entries file, any other hash sorts it before. The manifest records must
        # come out in the same order either way. Both orders are forced here by name.
        with tempfile.TemporaryDirectory() as tmp:
            for stamp_hash in ("0123456789abcdef0123", "fedcba9876543210fedc"):
                package = Path(tmp) / stamp_hash
                package.mkdir()
                (package / ".runtime-profile-entries").write_text(
                    "CFLAGS=fixture\n", encoding="utf-8")
                (package / f".runtime-profile-{stamp_hash}").write_bytes(b"")
                (package / "build-report.json").write_text("{}", encoding="utf-8")
                paths = [record["path"] for record in package_cache._artifact_records(package)]
                self.assertEqual(
                    paths,
                    [f".runtime-profile-{stamp_hash}",
                     ".runtime-profile-entries",
                     "build-report.json"],
                    "the record order follows the stamp's hash, so two output roots "
                    "building the same inputs write different completion manifests",
                )

    def test_completion_manifest_accepts_gcc_runtime_dll_artifact_names(self) -> None:
        # Host runtime closure DLLs ship inside packages and GCC/MSYS2 library
        # names contain '+' (libstdc++-6.dll). The artifact rule must mirror
        # is_valid_artifact_path() in src/core/nk_title_manifest.c so the
        # completion manifest never records what the native validator rejects.
        package_dir = self.root / "package"
        package_dir.mkdir()
        executable = package_dir / "synthetic.exe"
        image = package_dir / "synthetic_image.bin"
        generated = package_dir / "synthetic_recomp.o"
        runtime_dll = package_dir / "libstdc++-6.dll"
        notices = package_dir / "THIRD_PARTY_LICENSES"
        notices.mkdir()
        notice = notices / "Sdl3_ttf-zlib.txt"
        executable.write_bytes(b"native")
        image.write_bytes(b"image")
        generated.write_bytes(b"object")
        runtime_dll.write_bytes(b"dll")
        notice.write_text("licence text\n", encoding="utf-8")
        key = self.key()
        cache = package_cache.cache_metadata(
            key, {"profile": "none", "funcs_per_chunk": 2000}
        )
        package = {
            "format": "nakagawa-aot-package",
            "schema_version": 2,
            "title": {
                "id": self.identity["manifest"]["id"],
                "manifest_sha256": self.inputs["manifest"]["sha256"],
            },
            "title_input_identity": self.identity,
            "cache": cache,
            "inputs": self.inputs,
            "executable": {
                "path": executable.name,
                "sha256": package_cache.sha256_file(executable),
            },
            "generated_objects": [{
                "path": generated.name,
                "sha256": package_cache.sha256_file(generated),
            }],
        }
        (package_dir / "package.json").write_text(
            package_cache.canonical_json(package), encoding="utf-8"
        )
        (package_dir / "build-report.json").write_text(
            package_cache.canonical_json({"cache": cache}), encoding="utf-8"
        )
        package_cache.write_completion_manifest(package_dir, key)
        valid, reason, _ = package_cache.validate_completion_manifest(
            package_dir, expected_key=key
        )
        self.assertTrue(valid, reason)
        manifest = json.loads(
            (package_dir / package_cache.COMPLETION_MANIFEST).read_text(
                encoding="utf-8"
            )
        )
        recorded = {record["path"] for record in manifest["artifacts"]}
        self.assertIn("libstdc++-6.dll", recorded)
        self.assertIn("THIRD_PARTY_LICENSES/Sdl3_ttf-zlib.txt", recorded)

        for good in ("libstdc++-6.dll", "libSDL3_ttf.so.0", "dir/libc++.so"):
            self.assertEqual(package_cache._safe_relative(good), good)
        for bad in (
            "..",
            "dir/../escape.dll",
            "back\\slash.dll",
            "C:/abs.dll",
            "/abs.dll",
            "CON.dll",
            "dir//empty.dll",
            "trailing.",
            "spa ce.dll",
            "semi;colon.dll",
        ):
            with self.subTest(path=bad):
                with self.assertRaises(package_cache.PackageCacheError):
                    package_cache._safe_relative(bad)

    def test_cli_and_planner_compute_the_same_key(self) -> None:
        manifest = json.loads(
            (ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8")
        )
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text(
            title_codegen_plan.canonical_json(manifest), encoding="utf-8"
        )
        elf_path = self.root / "synthetic.elf"
        elf_path.write_bytes(b"synthetic elf")
        executable_hash = package_cache.sha256_file(elf_path)
        plan = title_codegen_plan.build_plan(
            manifest,
            game_name="synthetic",
            game_elf=elf_path,
            build_dir=self.root / "build",
            codegen_profile="none",
        )
        input_hashes = title_codegen_plan._hash_package_inputs(
            manifest_path, elf_path, [], {}, None
        )
        identity = package_cache.build_title_input_identity(
            manifest=manifest,
            executable_name="synthetic.elf",
            executable_sha256=executable_hash,
            modules=[],
        )
        self.assertEqual(package_cache.validate_title_input_identity(identity), identity)
        environment = dict(os.environ)
        for mode in (True, False):
            with mock.patch.object(
                nk_cli, "_runtime_build_environment", return_value=environment
            ):
                cli_key = nk_cli._current_package_cache_key(
                    manifest, manifest_path, executable_hash, None, None, public_safe=mode
                    , title_input_identity=identity
                )
            planner_key, _planner_options, _tool_digests = title_codegen_plan._cache_key_for_build(
                input_hashes=input_hashes,
                title_input_identity=identity,
                plan=plan,
                selected_optional=set(),
                funcs_per_chunk=2000,
                public_safe=mode,
                compiler_name=environment.get("CC", "gcc"),
            )
            self.assertEqual(cli_key, planner_key)

    def test_compiler_target_is_the_c_compiler_not_the_planning_interpreter(self) -> None:
        # The native objects are built by CC, so the key must name that compiler's
        # target. The planner and the CLI can run under different interpreters (the
        # player's MSYS2 python and the Python on PATH report different sysconfig
        # platforms for the same gcc), so an interpreter-derived target made the native
        # key change between two builds of the same inputs.
        environment = {key: value for key, value in os.environ.items()
                       if key not in ("NK_TARGET_TRIPLE", "CC_TARGET")}
        gcc = shutil.which("gcc", path=environment.get("PATH"))
        if gcc is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is not on PATH, so there is no compiler target to read")
        expected = subprocess.run(
            [gcc, "-dumpmachine"], capture_output=True, text=True, check=True,
        ).stdout.strip()
        self.assertTrue(expected)
        # The interpreter's platform is varied on purpose and must not reach the key: the
        # mocks are asserted to be unconsulted, so a future regression that reads them
        # fails here instead of silently passing with the value unchanged.
        targets = set()
        for machine, interpreter_platform in (("AMD64", "win-amd64"),
                                              ("AMD64", "mingw_x86_64_ucrt_gnu"),
                                              ("x86_64", "linux-x86_64")):
            with mock.patch("platform.machine", return_value=machine) as machine_probe, \
                    mock.patch("sysconfig.get_platform",
                               return_value=interpreter_platform) as platform_probe:
                targets.add(package_cache.compiler_target(environment))
            machine_probe.assert_not_called()
            platform_probe.assert_not_called()
        self.assertEqual(targets, {expected})
        self.assertEqual(
            package_cache.compiler_target({**environment, "CC": "no-such-compiler-nk"}),
            "no-such-compiler-nk:unavailable",
        )
        self.assertEqual(
            package_cache.compiler_target({**environment, "NK_TARGET_TRIPLE": "fixture-target"}),
            "fixture-target",
        )

    def test_compiler_target_reuses_the_shared_compiler_query(self) -> None:
        environment = {"CC": "synthetic-compiler", "PATH": ""}
        with (
            mock.patch.object(
                package_cache, "_compiler_executable", return_value="resolved-compiler"
            ),
            mock.patch.object(
                package_cache, "_compiler_query", return_value="synthetic-target"
            ) as query,
        ):
            target = package_cache.compiler_target(environment)

        self.assertEqual(target, "synthetic-target")
        query.assert_called_once_with("resolved-compiler", "-dumpmachine", environment)

    def test_llvm_tool_probe_failures_are_named_package_cache_errors(self) -> None:
        environment = {"PATH": "synthetic-path"}
        failures = (
            OSError("synthetic executable failure"),
            subprocess.TimeoutExpired("synthetic clang", 60),
        )
        for failure in failures:
            with self.subTest(failure=type(failure).__name__):
                with (
                    mock.patch.object(
                        package_cache.shutil, "which", return_value="synthetic-clang"
                    ),
                    mock.patch.object(package_cache.subprocess, "run", side_effect=failure),
                ):
                    with self.assertRaisesRegex(
                        package_cache.PackageCacheError, "clang -v could not run"
                    ):
                        package_cache._llvm_tool_identity("clang", environment, "-v")

    def test_makes_flags_are_read_as_make_reads_them(self) -> None:
        """Each spelling of a setting in MAKEFLAGS and GNUMAKEFLAGS, compared with GNU make itself."""
        cases: tuple[dict[str, str], ...] = (
            {}, {"V": "env"}, {"V": "", "MAKEFLAGS": "V?=a"},
            {"MAKEFLAGS": "V=a"}, {"MAKEFLAGS": "V:=a"}, {"MAKEFLAGS": "V::=a"}, {"MAKEFLAGS": "V+=a"},
            {"MAKEFLAGS": "V?=a"}, {"MAKEFLAGS": "-j2 -- V=a"}, {"MAKEFLAGS": "k V=a"}, {"MAKEFLAGS": "-j2"},
            {"MAKEFLAGS": "W=a XV=b V.c=d"}, {"MAKEFLAGS": "V=W=a"},
            {"MAKEFLAGS": "V=a V:=b"}, {"MAKEFLAGS": "V:=a V+=b"}, {"MAKEFLAGS": "V=a V?=b"}, {"MAKEFLAGS": "V=a V="},
            {"MAKEFLAGS": "V=a\\ b c"}, {"MAKEFLAGS": "V=a\\\\ b"}, {"MAKEFLAGS": "V=a\\\\\\ b"},
            {"V": "env", "MAKEFLAGS": "V=a"}, {"V": "env", "MAKEFLAGS": "V+=a"}, {"V": "env", "MAKEFLAGS": "V?=a"},
            {"V": "env", "MAKEFLAGS": "V="},
            {"GNUMAKEFLAGS": "V=a"}, {"GNUMAKEFLAGS": "V=a", "MAKEFLAGS": "V=b"},
            {"GNUMAKEFLAGS": "V=a", "MAKEFLAGS": "V+=b"}, {"GNUMAKEFLAGS": "V=a", "MAKEFLAGS": "V?=b"},
            {"MAKEFLAGS": "--eval=V:=a"}, {"MAKEFLAGS": "--eval=V=a -j2"}, {"MAKEFLAGS": "--eval V=a"},
            {"MAKEFLAGS": "--ev=V=a"}, {"MAKEFLAGS": "-EV=a"}, {"MAKEFLAGS": "-kEV=a"}, {"MAKEFLAGS": "kE V=a"},
            {"MAKEFLAGS": "--eval=V\\ =\\ a"}, {"MAKEFLAGS": "--eval=W=b V=a"},
            {"MAKEFLAGS": "V\\ =\\ a"}, {"MAKEFLAGS": "V\\ :=a"}, {"MAKEFLAGS": "V=a\\ "},
            {"MAKEFLAGS": "\\V=a"}, {"MAKEFLAGS": "V\\=a"}, {"MAKEFLAGS": r"V=ll\vm"}, {"MAKEFLAGS": r"V=C:\Games\x"},
            {"MAKEFLAGS": "V=a\nb"}, {"MAKEFLAGS": "V=a$$$$b"}, {"V": "a$$b"},
            {"MAKEFLAGS": "-j2 --no-print-directory --output-sync=none -- V=a"},
            {"MAKEFLAGS": "\n-EV=llvm"}, {"MAKEFLAGS": "\r\v\f-EV=a"}, {"MAKEFLAGS": "\nV=a"},
        )
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("TOOLCHAIN_MISSING: no make on PATH")
        makefile = self.root / "flags.mk"
        makefile.write_text("$(info [$(V)]end)\nall:\n", encoding="utf-8")
        plain = {name: value for name, value in os.environ.items()
                 if name.upper() not in ("V", "MAKEFLAGS", "GNUMAKEFLAGS", "MFLAGS", "MAKELEVEL")}
        for case in cases:
            with self.subTest(case=case):
                run = subprocess.run([make, "-f", str(makefile), f"BUILD_ROOT={(self.root / 'build').as_posix()}"],
                                     env=plain | case, capture_output=True, text=True, timeout=60)
                self.assertEqual(run.stdout.partition("]end")[0],
                                 f"[{package_cache._package_make_variable(case, 'V')}", run.stderr)

    def test_a_value_only_make_can_work_out_is_refused(self) -> None:
        """What the reader doesn't follow is never "not set": no gate and no cache key guesses. Most of
        these set V in Make itself, and the others are refused because they look as if they did."""
        for case in (
                "V!=echo\\ a", "V=$(W)", "V=$(W) V+=b", "V=a$$b", "$(X)", "V$(N)=a", "V$$(N)=a", "kI V=a", "W=$(X)", "--eval=$(X)",
                "--eval=override\\ V=a", "--eval=include\\ x.mk", "--eval=undefine\\ V", "--eval=V=a\\ \\#c",
                "--eval=V+=a", "--eval=V=a V+=b", "V=b --eval=V=a", "-- --eval=V=a", "--eval=", "-E",
                "-I V=a", "-W V=a", "-o V=a", "-C V=a", "--directory V=a"):
            for flags in ("MAKEFLAGS", "GNUMAKEFLAGS"):
                with self.subTest(flags=flags, case=case), self.assertRaisesRegex(
                        package_cache.PackageCacheError,
                        f"{flags} holds something only Make can work out .* V isn't known here; take it out of {flags}$"):
                    package_cache._package_make_variable({flags: case}, "V")
        for environment in ({"V": "$(W)"}, {"V": "env", "MAKEFLAGS": "--eval=V=a"}):
            with self.subTest(environment=environment), self.assertRaises(package_cache.PackageCacheError):
                package_cache._package_make_variable(environment, "V")
        with self.assertRaisesRegex(package_cache.PackageCacheError, "^V holds .*; set V to the plain value$"):
            package_cache._package_make_variable({"V": "$(W)"}, "V")
        # `:::=` came with GNU make 4.4; an older one ignores it, and a setting too many is the safe side.
        self.assertEqual(package_cache._package_make_variable({"MAKEFLAGS": "V:::=a"}, "V"), "a")

    def test_a_trapped_build_is_seen_in_makes_flags(self) -> None:
        for environment in ({"NAN_TRAP": "1"}, {"MAKEFLAGS": "NAN_TRAP=1"}, {"GNUMAKEFLAGS": "NAN_TRAP:=1"}):
            self.assertTrue(package_cache.nan_trap_enabled(environment), environment)
        self.assertFalse(package_cache.nan_trap_enabled({"NAN_TRAP": "1", "MAKEFLAGS": "NAN_TRAP=0"}))

    def test_enhancement_package_location_is_shared_by_guard_and_cache_key(self) -> None:
        package_path = self.root / "synthetic-enhancement.json"
        package_path.write_text(json.dumps({
            "schema_version": 1, "id": "synthetic.enhancement",
            "display_name": "Synthetic Frame Rate Overlay", "version": "1.0.0",
            "category": "presentation_only", "target_title_id": "*",
            "capabilities": ["hud_overlay", "fps_counter"],
        }), encoding="utf-8")
        environments = (
            ({"MAKEFLAGS": f"-j3 ENHANCEMENT_PACKAGE={package_path.as_posix()}"},
             "MAKEFLAGS ENHANCEMENT_PACKAGE"),
            ({"CODEGEN_USER_ARGS": f"--enhancement-package {package_path}"},
             "CODEGEN_USER_ARGS --enhancement-package"),
            ({"CODEGEN_USER_ARGS": f"--enhancement-package={package_path}"},
             "CODEGEN_USER_ARGS --enhancement-package"),
            ({"MAKEFLAGS": f"CODEGEN_USER_ARGS=--enhancement-package={package_path.as_posix()}"},
             "MAKEFLAGS CODEGEN_USER_ARGS --enhancement-package"),
        )
        for environment, expected_source in environments:
            with self.subTest(environment=environment):
                self.assertEqual(
                    package_cache.ambient_enhancement_package(environment),
                    expected_source,
                )
                options = package_cache.enhancement_package_options(environment)
                self.assertEqual(
                    options["enhancement_package_id"], "synthetic.enhancement"
                )

    def test_an_ambient_refusal_says_what_is_known_and_where_it_is_set(self) -> None:
        def refusal(environment: dict[str, str]) -> str:
            place = package_cache.ambient_enhancement_package(environment)
            assert place is not None
            return cast(str, package_cache.ambient_package_refusal(place))

        self.assertEqual(refusal({"ENHANCEMENT_PACKAGE": "x"}),
                         "the environment names an enhancement package (ENHANCEMENT_PACKAGE); unset it")
        self.assertEqual(refusal({"CODEGEN_USER_ARGS": "--enhancement-package=x"}),
                         "the environment names an enhancement package (CODEGEN_USER_ARGS --enhancement-package); unset it")
        self.assertEqual(refusal({"GNUMAKEFLAGS": "\n-EENHANCEMENT_PACKAGE=x"}),
                         "the environment names an enhancement package (GNUMAKEFLAGS ENHANCEMENT_PACKAGE); "
                         "take it out of GNUMAKEFLAGS")
        # An unrelated reference: nobody but Make knows whether it names a package.
        self.assertEqual(refusal({"MAKEFLAGS": "W=$(X)"}),
                         "the environment may name an enhancement package (MAKEFLAGS, which only Make can work out); "
                         "take it out of MAKEFLAGS")

    def test_completion_manifest_checks_aot_key_components_once(self) -> None:
        package_dir, key, _ = self._new_package_dir("single-aot-key-check")
        package_cache.write_completion_manifest(package_dir, key)
        original = package_cache._key_components

        with mock.patch.object(package_cache, "_key_components", wraps=original) as check:
            status, reason, _document = package_cache._check_completion_manifest(
                package_dir, expected_key=key
            )

        self.assertEqual(status, package_cache._COMPLETION_OK, reason)
        self.assertEqual(
            sum(call.args[1] == "aot" for call in check.call_args_list), 1
        )

    def test_relative_cc_resolves_identity_and_target_to_the_same_compiler(self) -> None:
        # A relative CC that PATH does not provide names a file under the repository root.
        # The identity and the target must resolve that one file: otherwise the key could
        # fingerprint one compiler while naming the target of another.
        with tempfile.TemporaryDirectory() as tmp:
            repository = Path(tmp).resolve()
            compiler = repository / "nk-fixture-cc"
            compiler.write_bytes(b"fixture compiler bytes")
            environment = {"CC": "nk-fixture-cc", "PATH": ""}
            completed = subprocess.CompletedProcess(
                [str(compiler), "-dumpmachine"], 0, stdout="fixture-target\n", stderr="",
            )
            with mock.patch.object(package_cache.subprocess, "run",
                                   return_value=completed) as run:
                target = package_cache.compiler_target(
                    environment, repository_root=repository,
                )
            self.assertEqual(target, "fixture-target")
            self.assertEqual(run.call_args.args[0], [str(compiler), "-dumpmachine"])
            # The fixture file is not a program, so it reports no version and no
            # programs; the identity still names its bytes and says so.
            self.assertEqual(
                package_cache.compiler_identity(
                    environment=environment, repository_root=repository,
                ),
                f"nk-fixture-cc:{package_cache.sha256_file(compiler)}|version=unavailable"
                "|cc1:unavailable|as:unavailable|ld:unavailable",
            )
            # Without the repository root neither can find the compiler, and both say so.
            self.assertEqual(
                package_cache.compiler_target(environment),
                "nk-fixture-cc:unavailable",
            )
            self.assertEqual(
                package_cache.compiler_identity(environment=environment),
                "nk-fixture-cc:unavailable",
            )

    def _fake_toolchain(self, root: Path) -> tuple[dict[str, str], dict[str, Path]]:
        """A driver and the three programs it names, answered by a stand-in for ``run``."""
        driver = root / "nk-fake-cc"
        driver.write_bytes(b"driver bytes")
        programs = {}
        for name in package_cache.COMPILER_PROGRAMS:
            programs[name] = root / f"{name}-program"
            programs[name].write_bytes(f"{name} bytes".encode("utf-8"))
        return {"CC": driver.name, "PATH": ""}, programs

    def _identity(self, environment: dict[str, str], programs: dict[str, Path],
                  version: str = "16.2.0", root: Path | None = None) -> str:
        def run(argv, **_kwargs):
            argument = argv[1]
            if argument == "-dumpfullversion":
                return subprocess.CompletedProcess(argv, 0, stdout=version + "\n", stderr="")
            name = argument.removeprefix("-print-prog-name=")
            return subprocess.CompletedProcess(argv, 0, stdout=str(programs[name]) + "\n",
                                               stderr="")
        with mock.patch.object(package_cache.subprocess, "run", side_effect=run):
            return str(package_cache.compiler_identity(
                environment=environment,
                repository_root=root if root is not None else self._toolchain_root,
            ))

    def test_compiler_identity_names_the_programs_the_driver_runs(self) -> None:
        # A binutils update replaces the assembler and the linker and leaves the driver
        # alone; the identity, and so the native key, must change with it. The driver
        # hash alone did not.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            self._toolchain_root = root
            environment, programs = self._fake_toolchain(root)
            first = self._identity(environment, programs)
            self.assertTrue(first.startswith(
                f"nk-fake-cc:{package_cache.sha256_file(root / 'nk-fake-cc')}|version=16.2.0|"))
            for path in programs.values():
                self.assertIn(f"{path.name}:{package_cache.sha256_file(path)}", first)
            self.assertNotIn(str(root), first)
            self.assertEqual(self._identity(environment, programs), first)
            for name in package_cache.COMPILER_PROGRAMS:
                original = programs[name].read_bytes()
                programs[name].write_bytes(original + b" updated")
                changed = self._identity(environment, programs)
                self.assertNotEqual(changed, first, name)
                programs[name].write_bytes(original)
            self.assertNotEqual(self._identity(environment, programs, "16.3.0"), first)
            # An unchanged toolchain at another path keeps its identity.
            moved = root / "moved"
            moved.mkdir()
            moved_programs = {}
            for name, path in programs.items():
                moved_programs[name] = moved / path.name
                shutil.copyfile(path, moved_programs[name])
            shutil.copyfile(root / "nk-fake-cc", moved / "nk-fake-cc")
            self.assertEqual(self._identity(environment, moved_programs, root=moved), first)

    def test_object_key_tracks_the_compiler_and_assembler_only(self) -> None:
        environment, programs = self._fake_toolchain(self.root)
        driver = self.root / environment["CC"]
        command = package_cache.parse_compile_command("nk-fake-cc -c a.c -o a.o")

        def run(argv: list[str], **_kwargs: Any) -> subprocess.CompletedProcess[str]:
            if argv[1] == "-v":
                return subprocess.CompletedProcess(argv, 0, stdout="", stderr="fixed version")
            name = argv[1].removeprefix("-print-prog-name=")
            return subprocess.CompletedProcess(argv, 0, stdout=str(programs[name]), stderr="")

        def key() -> str:
            identity = package_cache.object_compiler_identity(environment["CC"], environment=environment)
            assert identity is not None
            return str(package_cache.object_cache_key(
                command, compiler_identity_text=identity, build_dir="", preprocessed=b"int x;\n",
            ))

        with mock.patch.object(package_cache.shutil, "which", return_value=str(driver)), \
                mock.patch.object(package_cache.subprocess, "run", side_effect=run):
            original = key()
            for name in ("cc1", "as", "ld"):
                with self.subTest(program=name):
                    path = programs[name]
                    before = path.read_bytes()
                    path.write_bytes(before.upper())
                    changed = key()
                    path.write_bytes(before)
                    if name == "ld":
                        self.assertEqual(changed, original)
                    else:
                        self.assertNotEqual(changed, original)
                    self.assertEqual(key(), original)

            programs["as"].unlink()
            self.assertIsNone(package_cache.object_compiler_identity(environment["CC"], environment=environment))
        self.assertIn("|as:unavailable|", self._identity(environment, programs, root=self.root))

    def test_clang_is_named_by_the_program_its_driver_runs(self) -> None:
        # #5959: Clang has no cc1, so no object it compiled was ever reused. An NDK's driver is
        # a script with the same text in every NDK: the Clang it starts tells two of them apart.
        environment, programs = self._fake_toolchain(self.root)
        driver = self.root / environment["CC"]
        clang, linker = programs["cc1"], programs["ld"]
        report = "Vendor (1, +pgo) clang version 18.0.3 (https://example.invalid/llvm 5e96)\nTarget: x\n"

        def run(argv: list[str], **_kwargs: Any) -> subprocess.CompletedProcess[str]:
            if argv[1] == "--version":
                return subprocess.CompletedProcess(argv, 0, stdout=report, stderr="")
            if argv[1] == "-v":
                return subprocess.CompletedProcess(argv, 0, stdout="", stderr=report)
            if argv[1] == "-###":
                quoted = [json.dumps(str(path)) for path in ([clang] if "-c" in argv else [clang, linker])]
                lines = [f' {name} "-o" "x"' for name in quoted]
                return subprocess.CompletedProcess(
                    argv, 0, stdout="", stderr="\n".join([report, " (in-process)", *lines]))
            if argv[1].startswith("-print-prog-name="):  # a bare name: Clang found none
                return subprocess.CompletedProcess(argv, 0, stdout=argv[1].partition("=")[2], stderr="")
            return subprocess.CompletedProcess(argv, 1, stdout="", stderr="no input files")

        def which(name: str, path: str | None = None) -> str | None:
            named = driver if name == environment["CC"] else Path(name)
            return str(named) if named.is_absolute() and named.is_file() else None

        def identities() -> tuple[str | None, str]:
            return (package_cache.object_compiler_identity(environment["CC"], environment=environment),
                    package_cache.compiler_identity(environment=environment))

        with mock.patch.object(package_cache.shutil, "which", side_effect=which), \
                mock.patch.object(package_cache.subprocess, "run", side_effect=run):
            compiled, package = identities()
            self.assertIsNotNone(compiled)
            self.assertIn("|version=18.0.3|", package)
            self.assertNotIn("unavailable", package)
            self.assertNotIn("/", package)
            self.assertEqual(identities(), (compiled, package))
            linker.write_bytes(b"another linker")
            self.assertEqual(identities()[0], compiled, "an object needs no linker")
            self.assertNotEqual(identities()[1], package)
            clang.write_bytes(b"another Clang")
            self.assertNotEqual(identities()[0], compiled)
            clang.unlink()
            self.assertIsNone(identities()[0], "a Clang that can't be named reuses nothing")
            self.assertIn("|cc1:unavailable|", identities()[1])

    def test_compiler_identity_changes_the_native_key_alone(self) -> None:
        old = self.key(compiler="gcc:" + "1" * 64)
        new = self.key(compiler="gcc:" + "1" * 64 + "|version=16.2.0|as:" + "2" * 64)
        decision = package_cache.compare_cache_keys(old, new)
        self.assertEqual(decision.action, "native-recompile")
        self.assertTrue(decision.generated_c_reusable)
        self.assertEqual(decision.reasons, ("native:compiler_identity",))

    def _digest_tree(self, root: Path) -> None:
        for relative in (
            "Makefile", "mk/nk_ui.mk", "src/rt/recomp.c", "src/core/nk_json.c",
            "src/ui/nk_ui.c", "src/player/main.c", "third_party/clay/clay.h",
            "third_party/stb/stb_image.h",
            "third_party/portable-snippets/safe-math/safe-math.h",
            "third_party/libchdr/src/libchdr_chd.c",
        ):
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"/* {relative} */\n", encoding="utf-8")

    def test_runtime_digest_follows_what_a_package_compiles(self) -> None:
        # The runtime package compiles src/rt, the core it links, the overlay's UI
        # library (src/ui) and the third-party headers those include, under the
        # Makefile and its fragments. The player is not part of a package.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            self._digest_tree(root)
            base = package_cache.source_tree_digest(root)
            for relative in (
                "Makefile", "mk/nk_ui.mk", "src/rt/recomp.c", "src/core/nk_json.c",
                "src/ui/nk_ui.c", "third_party/clay/clay.h", "third_party/stb/stb_image.h",
                "third_party/portable-snippets/safe-math/safe-math.h",
            ):
                path = root / relative
                original = path.read_bytes()
                path.write_bytes(original + b"/* changed */\n")
                self.assertNotEqual(package_cache.source_tree_digest(root), base, relative)
                path.write_bytes(original)
            for relative in ("src/player/main.c", "third_party/libchdr/src/libchdr_chd.c"):
                path = root / relative
                path.write_bytes(path.read_bytes() + b"/* changed */\n")
                self.assertEqual(package_cache.source_tree_digest(root), base, relative)

    def test_runtime_digest_changes_when_an_embedded_shader_blob_changes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            shader_root = root / "src" / "rt" / "gpu_sdl3vk"
            shader_root.mkdir(parents=True)
            shader_blobs = [shader_root / f"synthetic_shader{suffix}"
                            for suffix in (".inc", ".comp", ".vert", ".frag")]
            for shader_blob in shader_blobs:
                shader_blob.write_bytes(b"first embedded shader bytes")
            first = package_cache.source_tree_digest(root, directories=("src/rt",))

            for shader_blob in shader_blobs:
                with self.subTest(suffix=shader_blob.suffix):
                    shader_blob.write_bytes(b"updated embedded shader bytes")
                    self.assertNotEqual(
                        package_cache.source_tree_digest(root, directories=("src/rt",)),
                        first,
                    )
                    shader_blob.write_bytes(b"first embedded shader bytes")


    def test_player_runtime_digest_counts_the_same_source_suffixes(self) -> None:
        text = (ROOT / "src" / "core" / "nk_title_manifest.c").read_text(encoding="utf-8")
        start = text.index("static bool package_source_suffix_counts(")
        block = re.search(r"suffixes\[\]\s*=\s*\{(.*?)\};", text[start:], re.S)
        self.assertIsNotNone(block)
        assert block is not None
        native_suffixes = set(re.findall(r'"([^"]+)"', block.group(1)))
        self.assertEqual(native_suffixes, package_cache.RUNTIME_SOURCE_SUFFIXES)

    def test_runtime_digest_lists_every_third_party_directory_the_runtime_uses(self) -> None:
        # A runtime source that includes a third-party header, or a runtime flag that
        # names a third-party include directory, makes that directory part of the
        # package; a change there must rebuild it.
        listed = set(package_cache.RUNTIME_SOURCE_DIRECTORIES)
        used: set[str] = set()
        include = re.compile(r'#\s*include\s*[<"](?:\.\./)*(third_party/[^/">]+)')
        for directory in ("src/rt", "src/ui", "src/core"):
            for path in (ROOT / directory).rglob("*"):
                if path.suffix in {".c", ".h"} and path.is_file():
                    used.update(include.findall(path.read_text(encoding="utf-8",
                                                               errors="replace")))
        lines = read_makefile(ROOT).splitlines()
        start = next(i for i, line in enumerate(lines) if line.startswith("RT_NK_UI_FLAGS"))
        flags = [lines[start]]
        while flags[-1].endswith("\\"):
            flags.append(lines[start + len(flags)])
        used.update(re.findall(r"-I(third_party/[^\s/\\]+)", " ".join(flags)))
        self.assertIn("third_party/clay", used)
        self.assertIn("third_party/stb", used)
        self.assertEqual(sorted(used - listed), [])
        for directory in ("src/rt", "src/core", "src/ui"):
            self.assertIn(directory, listed)
        self.assertNotIn("src/player", listed)

    def test_player_runtime_digest_lists_the_same_directories(self) -> None:
        # The player computes the same digest in C (package_runtime_source_digest in
        # src/core/nk_title_manifest.c) to tell whether a package is outdated; a directory
        # listed on one side only makes every package look outdated to this build.
        text = (ROOT / "src" / "core" / "nk_title_manifest.c").read_text(encoding="utf-8")
        start = text.index("static bool package_runtime_source_digest(")
        block = re.search(r"source_dirs\[\]\s*=\s*\{(.*?)\};", text[start:], re.S)
        if block is None:
            self.fail("package_runtime_source_digest has no source_dirs list")
        names = re.findall(r'"([^"]+)"', block.group(1))
        self.assertEqual(sorted(names), sorted(package_cache.RUNTIME_SOURCE_DIRECTORIES))

    # A generated-code stage: the outputs of one generation phase, named as the planner
    # names them for the game "game", recorded with the package completion discipline.
    STAGE_FILES = {
        "game_recomp.c": b"generated entry table",
        "game_recomp_0.c": b"generated chunk 0",
        "game_recomp_1.c": b"generated chunk 1",
        "game_recomp_funcs.h": b"generated declarations",
        "game_recomp_stubs.txt": b"generated stub report",
        "game_image.bin": b"runtime image",
        "game_imports.toml": b"import table",
    }
    STAGE_REQUIRED = {
        "game_recomp.c", "game_recomp_funcs.h", "game_recomp_stubs.txt",
        "game_image.bin", "game_imports.toml",
    }

    def _aot_stage(self, name: str, key=None, files=None) -> tuple[Path, dict]:
        stage = self.root / name
        stage.mkdir()
        for file_name, data in (files or self.STAGE_FILES).items():
            (stage / file_name).write_bytes(data)
        key = key or self.key()
        package_cache.write_completion_manifest(
            stage, key, title_input_identity=self.identity
        )
        return stage, key

    def _stage_decision(self, stage: Path, key) -> package_cache.AotStageDecision:
        return package_cache.evaluate_aot_stage(
            stage, key, required_paths=set(self.STAGE_REQUIRED)
        )

    def test_aot_stage_is_accepted_with_an_intact_record_and_equal_generated_code_key(self) -> None:
        stage, key = self._aot_stage("stage")
        decision = self._stage_decision(stage, key)
        self.assertTrue(decision.accepted, decision)
        self.assertEqual(decision.code, package_cache.AOT_STAGE_ACCEPTED)
        self.assertEqual(decision.reasons, ())
        self.assertEqual(decision.artifacts, {
            name: package_cache.sha256_bytes(data) for name, data in self.STAGE_FILES.items()
        })
        # Generated C does not depend on the native toolchain, exactly as the
        # native-only reuse of a package's generated C allows.
        native_change = self._stage_decision(stage, self.key(compiler="gcc:other"))
        self.assertTrue(native_change.accepted, native_change)

    def test_a_change_to_any_generator_file_refuses_the_old_generated_code(self) -> None:
        """An update that changes one file the generator uses translates the game again (#5696)."""
        root = self.root / "source"
        for name in package_cache.ANALYZER_SOURCES:
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, root / name)
        unrelated = root / "src/rt/hle.c"
        unrelated.write_bytes(b"before")

        def current():
            return self.key(analyzer_sha256=package_cache.analyzer_sources_sha256(root),
                            runtime_source_digest=package_cache.source_tree_digest(root))

        stage, _key = self._aot_stage("before-the-update", current())
        self.assertTrue(self._stage_decision(stage, current()).accepted)
        unrelated.write_bytes(b"after")
        self.assertTrue(self._stage_decision(stage, current()).accepted)
        for name in package_cache.ANALYZER_SOURCES:
            with self.subTest(name=name):
                original = (root / name).read_bytes()
                (root / name).write_bytes(original + b"# fixed\n")
                decision = self._stage_decision(stage, current())
                (root / name).write_bytes(original)
                self.assertFalse(decision.accepted)
                self.assertEqual(decision.code, package_cache.AOT_STAGE_GENERATOR_CHANGED)
                self.assertEqual(decision.reasons, ("aot:analyzer_sha256",))

    def test_every_aot_stage_refusal_is_named(self) -> None:
        stage, key = self._aot_stage("refusals")

        def refused(directory: Path, current, code: str, *reasons: str) -> None:
            decision = self._stage_decision(directory, current)
            self.assertFalse(decision.accepted, decision)
            self.assertEqual(decision.code, code, decision)
            self.assertEqual(decision.artifacts, {})
            for reason in reasons:
                self.assertIn(reason, decision.reasons)

        # A changed input, generator or codegen option is a key mismatch, named by
        # what changed, with every changed component listed.
        refused(stage, self.key(input_hashes={**self.inputs, "manifest": {"sha256": "7" * 64}}),
                package_cache.AOT_STAGE_INPUT_CHANGED, "aot:manifest_sha256")
        changed_identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[],
            disc_id="TEST00001",
            region="TEST",
            disc_version="1.01",
        )
        refused(stage, self.key(title_input_identity=changed_identity),
                package_cache.AOT_STAGE_INPUT_CHANGED, "aot:title_input_identity_sha256")
        refused(stage, self.key(codegen_sha256="8" * 64),
                package_cache.AOT_STAGE_GENERATOR_CHANGED, "aot:codegen_sha256")
        refused(stage, self.key(analyzer_sha256="8" * 64),
                package_cache.AOT_STAGE_GENERATOR_CHANGED, "aot:analyzer_sha256")
        refused(stage, self.key(generated_code_abi_epoch=package_cache.GENERATED_CODE_ABI_EPOCH + 1),
                package_cache.AOT_STAGE_GENERATOR_CHANGED, "aot:generated_code_abi_epoch")
        refused(stage, self.key(generated_code_abi_epoch=package_cache.GENERATED_CODE_ABI_EPOCH - 1),
                package_cache.AOT_STAGE_GENERATOR_CHANGED, "aot:generated_code_abi_epoch")
        refused(stage, self.key(codegen_options={"profile": "none", "funcs_per_chunk": 1000}),
                package_cache.AOT_STAGE_OPTIONS_CHANGED, "aot:codegen_options_sha256")
        refused(
            stage,
            self.key(
                input_hashes={**self.inputs, "manifest": {"sha256": "7" * 64}},
                codegen_options={"profile": "none", "funcs_per_chunk": 1000},
            ),
            package_cache.AOT_STAGE_INPUT_CHANGED,
            "aot:manifest_sha256", "aot:codegen_options_sha256",
        )

        # A tampered, extended or shortened stage fails its own record.
        tampered, _ = self._aot_stage("tampered")
        (tampered / "game_recomp_1.c").write_bytes(b"generated chunk 1, edited")
        refused(tampered, key, package_cache.AOT_STAGE_ARTIFACT_MISMATCH,
                "completion artifact digest mismatch: game_recomp_1.c")
        extended, _ = self._aot_stage("extended")
        (extended / "game_recomp_2.c").write_bytes(b"a chunk the record never named")
        refused(extended, key, package_cache.AOT_STAGE_ARTIFACT_MISMATCH,
                "completion manifest artifact set does not match the package")
        shortened, _ = self._aot_stage("shortened")
        (shortened / "game_recomp_0.c").unlink()
        refused(shortened, key, package_cache.AOT_STAGE_ARTIFACT_MISMATCH,
                "completion artifact is missing: game_recomp_0.c")

        # A stage without its completion record, or with a record that does not
        # describe a complete generation phase, is never compiled.
        unrecorded, _ = self._aot_stage("unrecorded")
        (unrecorded / package_cache.COMPLETION_MANIFEST).unlink()
        refused(unrecorded, key, package_cache.AOT_STAGE_RECORD_MISSING)
        refused(self.root / "absent", key, package_cache.AOT_STAGE_RECORD_MISSING)
        partial_files = dict(self.STAGE_FILES)
        del partial_files["game_imports.toml"]
        partial, _ = self._aot_stage("partial", files=partial_files)
        refused(partial, key, package_cache.AOT_STAGE_INCOMPLETE,
                "completion manifest does not cover game_imports.toml")
        incomplete, _ = self._aot_stage("incomplete")
        record_path = incomplete / package_cache.COMPLETION_MANIFEST
        record = json.loads(record_path.read_text(encoding="utf-8"))
        record["status"] = "running"
        record_path.write_text(package_cache.canonical_json(record), encoding="utf-8")
        refused(incomplete, key, package_cache.AOT_STAGE_RECORD_INVALID,
                "completion manifest does not mark a complete build")

        self.assertEqual(
            set(package_cache.AOT_STAGE_REFUSAL_CODES),
            {
                package_cache.AOT_STAGE_RECORD_MISSING,
                package_cache.AOT_STAGE_RECORD_INVALID,
                package_cache.AOT_STAGE_ARTIFACT_MISMATCH,
                package_cache.AOT_STAGE_INCOMPLETE,
                package_cache.AOT_STAGE_INPUT_CHANGED,
                package_cache.AOT_STAGE_GENERATOR_CHANGED,
                package_cache.AOT_STAGE_OPTIONS_CHANGED,
            },
        )

    def test_bringup_report_names_every_aot_stage_decision(self) -> None:
        schema = json.loads((ROOT / "assets" / "bringup_report.schema.json").read_text(
            encoding="utf-8"
        ))
        reuse = schema["properties"]["codegen_reuse"]["properties"]
        self.assertEqual(
            set(reuse["reason"]["enum"]),
            {"NONE", "PACKAGE_CACHE_REUSED", "AOT_STAGE_DECISION_MISSING",
             *package_cache.AOT_STAGE_REFUSAL_CODES},
        )
        self.assertEqual(reuse["status"]["enum"], list(nk_cli.AOT_STAGE_RESULT_STATUSES))
        for output, expected in (
            ("AOT_STAGE_REUSE: ACCEPTED AOT_STAGE_ACCEPTED\n",
             {"status": "REUSED", "reason": "NONE"}),
            ("make output\nAOT_STAGE_REUSE: REFUSED AOT_STAGE_INPUT_CHANGED: "
             "aot:manifest_sha256\nmore\n",
             {"status": "REGENERATED", "reason": "AOT_STAGE_INPUT_CHANGED"}),
            ("", {"status": "UNKNOWN", "reason": "AOT_STAGE_DECISION_MISSING"}),
            ("AOT_STAGE_REUSE: REFUSED AOT_STAGE_SOMETHING_NEW\n",
             {"status": "UNKNOWN", "reason": "AOT_STAGE_DECISION_MISSING"}),
        ):
            with self.subTest(output=output):
                args = nk_cli.argparse.Namespace(aot_stage_dir=self.root / "stage")
                nk_cli._record_aot_stage_decision(args, output)
                self.assertEqual(args.aot_stage_result, expected)
                report = nk_cli._new_bringup_report()
                report["codegen_reuse"] = args.aot_stage_result
                nk_cli.validate_bringup_report(report)

    def test_promotion_refuses_a_copy_that_fails_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            user_root = Path(tmp).resolve()
            cache_dir = user_root / "cache"
            entry_package = cache_dir / "entries" / ("a" * 16) / "package"
            entry_package.mkdir(parents=True)
            (entry_package / "package.json").write_text("{}", encoding="utf-8")
            target_dir = user_root / "packages" / "ABCD12345"
            target_dir.mkdir(parents=True)
            (target_dir / "package.json").write_text('{"previous": true}', encoding="utf-8")
            with mock.patch.object(
                package_cache, "validate_package_cache", return_value=(False, "digest mismatch")
            ):
                with self.assertRaisesRegex(nk_cli.PackageBuildError, "digest mismatch"):
                    nk_cli._promote_cache_entry(
                        entry_package, target_dir, cache_dir, {}, user_root, "ABCD12345"
                    )
            # The existing package stays in place and no staging directory is left behind.
            self.assertEqual(
                (target_dir / "package.json").read_text(encoding="utf-8"), '{"previous": true}'
            )
            self.assertEqual(
                [p.name for p in target_dir.parent.iterdir()], ["ABCD12345"]
            )

    def _promotion_fixture(self, root: Path, *, whole=False) -> tuple[Path, Path, Path]:
        cache_dir = root / "cache"
        entry_package = cache_dir / "entries" / ("a" * 16) / "package"
        entry_package.mkdir(parents=True)
        (entry_package / "package.json").write_text('{"new": true}', encoding="utf-8")
        target_dir = root / "packages" / "ABCD12345"
        if whole:
            self.installed_package(root, target_dir, "previous")
        else:
            target_dir.mkdir(parents=True)
            (target_dir / "package.json").write_text('{"previous": true}', encoding="utf-8")
        return cache_dir, entry_package, target_dir

    def _promote_with_record(self, root: Path, cache_dir: Path, entry_package: Path,
                             target_dir: Path, record) -> None:
        with mock.patch.object(package_cache, "validate_package_cache", return_value=(True, "")):
            nk_cli._promote_cache_entry(
                entry_package, target_dir, cache_dir, {}, root, "ABCD12345", record=record
            )

    def test_interrupted_previous_package_registration(self) -> None:
        for step in ("_atomic_write", "replace_folder"):
            with self.subTest(step=step):
                cache = self.root / step
                cache.mkdir()
                live = self.root / "packages" / step
                live.parent.mkdir(exist_ok=True)
                original, _ = self._completed_package(step + "-old")
                original.rename(live)
                staging, key = self._completed_package(step + "-new")
                (staging / "assets/nested.bin").write_bytes(b"new")
                package_cache.write_completion_manifest(staging, key)
                backup = nk_cli._swap_in_package_folder(staging, live, cache)
                with mock.patch.object(package_cache, step, side_effect=KeyboardInterrupt):
                    with self.assertRaises(KeyboardInterrupt):
                        package_cache.keep_previous_package(backup, live, cache)
                self.assertTrue(backup.is_dir())
                self.assertIsNone(nk_cli._restore_interrupted_swap(live, cache))
                old = cache / "rollback" / "packages" / live.name
                self.assertEqual((old / "assets/nested.bin").read_bytes(), b"nested")
                self.assertEqual((live / "assets/nested.bin").read_bytes(), b"new")
                self.assertFalse(backup.exists())

    def test_previous_package_survives_two_updates(self) -> None:
        """#6344: keep the whole last good package, including its own runtime."""
        cache = self.root / "cache" / "packages" / "ABCD12345"
        cache.mkdir(parents=True)
        live = self.root / "packages" / cache.name
        live.parent.mkdir()
        original, _ = self._completed_package("original")
        original.rename(live)
        save = self.root / "saves" / cache.name / "save"
        save.parent.mkdir(parents=True)
        save.write_bytes(b"mine")
        for name in ("first", "second"):
            staging, key = self._completed_package(name)
            (staging / "assets/nested.bin").write_bytes(name.encode())
            package_cache.write_completion_manifest(staging, key)
            nk_cli._swap_in_recorded_package(staging, live, cache, lambda: None)
            old = cache / "rollback" / "packages" / live.name
            self.assertTrue(old.is_dir())
            self.assertTrue(package_cache.validate_package_cache(old)[0])
            self.assertEqual((old / "assets/nested.bin").read_bytes(), b"nested")
            self.assertEqual((live / "assets/nested.bin").read_bytes(), name.encode())
            self.assertEqual(save.read_bytes(), b"mine")

    def test_promotion_keeps_the_previous_package_until_the_record_is_written(self) -> None:
        """#4660: the previous package is removed only after the identity record is written."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            cache_dir, entry_package, target_dir = self._promotion_fixture(root)
            seen: list[tuple[str, list[str]]] = []

            def record() -> None:
                backups = sorted(p.name for p in cache_dir.glob("previous-ABCD12345-*"))
                seen.append((
                    (target_dir / "package.json").read_text(encoding="utf-8"), backups
                ))
                self.assertEqual(
                    (cache_dir / backups[0] / "package.json").read_text(encoding="utf-8"),
                    '{"previous": true}',
                )

            self._promote_with_record(root, cache_dir, entry_package, target_dir, record)
            self.assertEqual(len(seen), 1)
            self.assertEqual(seen[0][0], '{"new": true}')
            self.assertEqual(len(seen[0][1]), 1)
            # Once the record is written the backup goes.
            self.assertEqual(list(cache_dir.glob("previous-ABCD12345-*")), [])
            self.assertEqual(
                (target_dir / "package.json").read_text(encoding="utf-8"), '{"new": true}'
            )

    def test_a_failed_or_stopped_record_write_puts_the_previous_package_back(self) -> None:
        """#4660: a failure or a cancel after the swap, at the record step, loses nothing."""
        for failure in (OSError(28, "No space left on device"), KeyboardInterrupt()):
            with self.subTest(failure=type(failure).__name__), \
                    tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                cache_dir, entry_package, target_dir = self._promotion_fixture(root)

                def record(error=failure) -> None:
                    raise error

                with self.assertRaises(type(failure)):
                    self._promote_with_record(root, cache_dir, entry_package, target_dir, record)
                self.assertEqual(
                    (target_dir / "package.json").read_text(encoding="utf-8"),
                    '{"previous": true}',
                )
                # No backup, discarded copy or staging folder is left behind, and the
                # cache entry still holds the new package for the next build.
                self.assertEqual(sorted(p.name for p in cache_dir.iterdir()), ["entries"])
                self.assertEqual([p.name for p in target_dir.parent.iterdir()], ["ABCD12345"])
                self.assertTrue((entry_package / "package.json").is_file())

    def test_failed_first_record_leaves_no_installed_package(self) -> None:
        root = self.root.resolve()
        cache, entry, target = self._promotion_fixture(root)
        target.rename(root / "uninstalled")
        record = mock.Mock(side_effect=OSError(28, "No space left on device"))
        with self.assertRaises(OSError):
            self._promote_with_record(root, cache, entry, target, record)
        record.assert_called_once()
        self.assertFalse(target.exists())
        self.assertTrue((entry / "package.json").is_file())

    def test_interrupted_rollback_recovers_only_the_committed_package(self) -> None:
        root = self.root.resolve()
        cache, entry, target = self._promotion_fixture(root, whole=True)
        move = nk_cli._replace_package_folder

        def interrupt(source: Path, destination: Path) -> None:
            if source.name.startswith("previous-"):
                raise KeyboardInterrupt
            move(source, destination)

        record = mock.Mock(side_effect=OSError(28, "No space left on device"))
        with mock.patch.object(nk_cli, "_replace_package_folder", side_effect=interrupt), \
                self.assertRaises(KeyboardInterrupt):
            self._promote_with_record(root, cache, entry, target, record)
        self.assertFalse(target.exists())
        self.assertEqual(len(list(cache.glob("previous-*"))), 1)
        self.assertIsNotNone(nk_cli._restore_interrupted_swap(target, cache))
        self.assertEqual((target / "marker").read_text(), "previous")

    def test_a_record_failure_with_no_way_back_keeps_the_backup(self) -> None:
        """#4660: if putting the previous package back fails as well, the first error
        is the one reported and the backup stays for _restore_interrupted_swap."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            cache_dir, entry_package, target_dir = self._promotion_fixture(root, whole=True)
            move = nk_cli._replace_package_folder

            def refuse_restore(source: Path, destination: Path) -> None:
                if source.name.startswith("previous-"):
                    raise PermissionError(13, "Access is denied")
                move(source, destination)

            def record() -> None:
                raise OSError(28, "No space left on device")

            with mock.patch.object(nk_cli, "_replace_package_folder", side_effect=refuse_restore):
                with self.assertRaises(OSError) as raised:
                    self._promote_with_record(root, cache_dir, entry_package, target_dir, record)
            self.assertEqual(raised.exception.errno, 28)
            backups = list(cache_dir.glob("previous-ABCD12345-*"))
            self.assertEqual(len(backups), 1)
            self.assertEqual(
                (backups[0] / "marker").read_text(encoding="utf-8"), "previous"
            )
            self.assertFalse(target_dir.exists())
            self.assertIsNotNone(nk_cli._restore_interrupted_swap(target_dir, cache_dir))
            self.assertEqual(
                (target_dir / "marker").read_text(encoding="utf-8"), "previous"
            )

    def test_a_failed_swap_never_reaches_the_record_and_keeps_the_previous_package(self) -> None:
        """#4660: a fault at the swap itself leaves the previous package in place."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            cache_dir, entry_package, target_dir = self._promotion_fixture(root)
            real_replace = os.replace
            recorded: list[bool] = []

            def failing_replace(src, dst):
                if Path(dst) == target_dir and ".staging-" in Path(src).name:
                    raise OSError(5, "Input/output error")
                real_replace(src, dst)

            with mock.patch.object(nk_cli.os, "replace", side_effect=failing_replace):
                with self.assertRaises(OSError):
                    self._promote_with_record(
                        root, cache_dir, entry_package, target_dir,
                        lambda: recorded.append(True),
                    )
            self.assertEqual(recorded, [])
            self.assertEqual(
                (target_dir / "package.json").read_text(encoding="utf-8"), '{"previous": true}'
            )
            self.assertEqual(list(cache_dir.glob("previous-ABCD12345-*")), [])
            self.assertEqual([p.name for p in target_dir.parent.iterdir()], ["ABCD12345"])

    def test_a_build_whose_record_write_fails_or_stops_leaves_the_old_game_valid(self) -> None:
        """#5958: a full disk or Ctrl+C at the record of a new build puts the old package back."""
        package_cache.write_local_title_input_identity(self.root, self.identity)
        record = package_cache.local_title_input_identity_path(self.root.resolve(), "TEST00001")
        old_record = record.read_bytes()
        target = self.root / "packages" / "TEST00001"
        target.parent.mkdir()
        old, key = self._completed_package("old")
        old.rename(target)
        old_manifest = (target / "completion-manifest.json").read_bytes()
        build = self.root / "build"
        shutil.copytree(target, build)
        (build / "assets" / "nested.bin").write_bytes(b"new")
        package_cache.write_completion_manifest(build, key)
        cache = self.root / "cache" / "packages" / "TEST00001"
        cache.mkdir(parents=True)
        state = types.SimpleNamespace(
            args=types.SimpleNamespace(target="host"), build_dir=build, cache_dir=cache,
            cache_key=key, disc_id="TEST00001", entry_root=None, native_only=False,
            package_started=0.0, reporter=mock.Mock(is_json_stdout=True), stage_observer=None,
            target_dir=target, title_input_identity=self.identity, user_root=self.root)
        for failure in (OSError(28, "No space left on device"), KeyboardInterrupt()):
            with self.subTest(failure=type(failure).__name__):
                with mock.patch.object(package_cache, "_atomic_write", side_effect=failure), \
                        self.assertRaises(type(failure)):
                    nk_cli._package_promote(state)
                self.assertEqual((target / "completion-manifest.json").read_bytes(), old_manifest)
                self.assertEqual(package_cache.validate_package_cache(target, expected_key=key)[0], True)
                self.assertEqual(record.read_bytes(), old_record)
                self.assertEqual(list(cache.iterdir()), [])
                self.assertEqual([path.name for path in target.parent.iterdir()], ["TEST00001"])
        self.assertEqual(nk_cli._package_promote(state), 0)
        self.assertEqual((target / "assets" / "nested.bin").read_bytes(), b"new")

    def test_four_processes_that_build_the_tools_at_once_each_get_a_whole_one(self) -> None:
        """#5958: no process starts a tool that another one is still writing."""
        sources = {
            *decrypt_tool.CLI_SOURCES, *disc_expand_tool.CORE_SOURCES,
            disc_expand_tool._platform_source(), *disc_expand_tool.CORE_HEADERS,
            *disc_expand_tool.LIBCHDR_SOURCES,
        }
        roots = [self.root / f"round-{index}" for index in range(20)]
        for root in roots:
            for relative in sources:
                path = root / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(relative.encode("utf-8"))
        self.assertEqual(in_four_processes(_build_both_tools, roots), [])
        for root in roots:
            # Each tool's folder is named by what the tool is made from (find_or_build_helper_tool).
            folders = {path.name.rpartition("-")[0]: path for path in (root / "build").iterdir()}
            self.assertEqual(sorted(folders), ["nk_decrypt", "nk_disc_expand"])
            self.assertEqual(len(list((root / "build").iterdir())), 2)
            suffix = ".exe" if os.name == "nt" else ""
            for tool, folder in folders.items():
                # No object file stays beside the tool.
                self.assertEqual({path.name for path in folder.iterdir()}, {tool + suffix, ".complete"})

    def test_a_folder_in_use_is_kept_when_whole_and_passed_over_when_not(self) -> None:
        """#5958: Windows refuses to replace a folder or a file that somebody has open."""
        place = self.root / "cache" / "shared"

        def make(folder: Path) -> None:
            (folder / "file").write_bytes(b"whole")

        def second(folder: Path) -> None:
            make(folder)
            package_cache.make_folder_once(place, make)  # Another process is done first.

        self.assertEqual(package_cache.make_folder_once(place, second), place)
        self.assertEqual([path.name for path in place.parent.iterdir()], ["shared"])
        # Whoever may read the folder around it may read this one.
        self.assertEqual(stat.S_IMODE(place.stat().st_mode), stat.S_IMODE(place.parent.stat().st_mode))

        (place / "file").write_bytes(b"half")
        with mock.patch.object(package_cache, "_OPEN_FILE_RETRY_DELAYS_S", ()), \
                mock.patch.object(package_cache.os, "replace",
                                  side_effect=PermissionError(13, "Access is denied")):
            own = package_cache.make_folder_once(place, make)
        self.assertNotEqual(own, place)
        self.assertEqual((own / "file").read_bytes(), b"whole")
        self.assertEqual(sorted(path.name for path in place.iterdir()), [".complete", "file"])
        # Once nobody has it open it is made whole, and a new key gives it new files.
        self.assertEqual(package_cache.make_folder_once(place, make), place)
        self.assertEqual((place / "file").read_bytes(), b"whole")
        with mock.patch.object(package_cache, "_copy_files_over",
                               wraps=package_cache._copy_files_over) as copy:
            self.assertEqual(package_cache.make_folder_once(place, make, "newer"), place)
        copy.assert_called_once()

    def _repair_a_folder_in_use(self, *, another_build_is_faster: bool) -> list[float]:
        """Repair a folder whose damaged file is open at first; return how long it waited."""
        place = self.root / "cache" / "shared"

        def make(folder: Path) -> None:
            for name in ("first", "second"):
                (folder / name).write_bytes(b"whole")

        real_replace = os.replace
        replaced: list[str] = []
        waited: list[float] = []

        def replace(source: Path, target: Path) -> None:
            if Path(target) == place or (Path(target).name == "second" and len(waited) < 2):
                raise PermissionError(13, "Access is denied")
            real_replace(source, target)
            replaced.append(Path(target).name)

        def wait(seconds: float) -> None:
            waited.append(seconds)
            if another_build_is_faster:
                (place / "second").write_bytes(b"whole")

        package_cache.make_folder_once(place, make)
        (place / "second").write_bytes(b"half")
        with mock.patch.object(package_cache, "_OPEN_FILE_RETRY_DELAYS_S", (0.1, 0.2, 0.3)), \
                mock.patch.object(package_cache.time, "sleep", side_effect=wait), \
                mock.patch.object(package_cache.os, "replace", side_effect=replace):
            self.assertEqual(package_cache.make_folder_once(place, make), place)
        self.assertEqual((place / "second").read_bytes(), b"whole")
        self.assertEqual([path.name for path in place.parent.iterdir()], ["shared"])
        # A file that is right already is left alone: somebody may be reading it.
        self.assertNotIn("first", replaced)
        return waited

    def test_a_file_that_is_open_for_a_moment_costs_no_second_folder(self) -> None:
        """#5958: a refused replace is tried again, unless another build was faster."""
        self.assertEqual(self._repair_a_folder_in_use(another_build_is_faster=False), [0.1, 0.2])
        self.assertEqual(self._repair_a_folder_in_use(another_build_is_faster=True), [0.1])

    def test_a_stopped_copy_leaves_nothing_and_a_killed_one_goes_a_day_later(self) -> None:
        """#5958: a work folder goes only when its process has ended and it is a day old."""
        place = self.root / "cache" / "shared"

        def stopped(folder: Path) -> None:
            (folder / "file").write_bytes(b"half")
            raise KeyboardInterrupt

        with self.assertRaises(KeyboardInterrupt):
            package_cache.make_folder_once(place, stopped)
        self.assertEqual(list(place.parent.iterdir()), [])

        ended = subprocess.Popen([sys.executable, "-c", ""])
        ended.wait()
        folders = {}
        for name, pid, hours in (("killed", ended.pid, 25), ("just killed", ended.pid, 0),
                                 ("running", os.getpid(), 25)):
            folders[name] = place.parent / f".other.{pid}-{name.replace(' ', '_')}.new"
            folders[name].mkdir()
            made = folders[name].stat().st_mtime - hours * 60 * 60
            os.utime(folders[name], (made, made))
        package_cache.make_folder_once(place, lambda folder: None)
        self.assertEqual({name for name, folder in folders.items() if folder.exists()},
                         {"just killed", "running"})

    def test_reusing_a_cache_entry_writes_the_record_before_the_previous_package_goes(self) -> None:
        """#4660 on the build's own route: _package_cache_check promotes a cache entry
        and a failed identity write keeps the package the player already had."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            cache_dir = root / "cache" / "packages" / "ABCD12345"
            key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
            entry_package = package_cache.cache_entry_root(cache_dir, key) / "package"
            entry_package.mkdir(parents=True)
            (entry_package / "package.json").write_text('{"new": true}', encoding="utf-8")
            target_dir = root / "packages" / "ABCD12345"
            target_dir.mkdir(parents=True)
            (target_dir / "package.json").write_text('{"previous": true}', encoding="utf-8")
            state = types.SimpleNamespace(
                actual_hash="a" * 64,
                args=mock.Mock(target="host", enhancement_package=None, experimental_60hz=False,
                               code_hook_package=None, ace_cull=False, instruction_trace=False,
                               aot_stage_dir=None),
                cache_dir=cache_dir, cached_header=None, disc_id="ABCD12345",
                entry={"title_id": "synthetic-allegrex-v1"}, manifest={},
                manifest_cache_path=root / "manifest.json", module_dir=None,
                reporter=mock.Mock(is_json_stdout=True), stage_observer=None,
                title_input_identity={"disc": {"id": "ABCD12345", "disc_version": None}},
                user_root=root,
            )
            with mock.patch.object(nk_cli, "_select_enhancement_package",
                                   return_value=(None, target_dir)), \
                    mock.patch.object(nk_cli, "_current_package_cache_key", return_value=key), \
                    mock.patch.object(package_cache, "validate_package_cache",
                                      side_effect=lambda path, **_kw: (
                                          (False, "stale") if Path(path) == target_dir
                                          else (True, ""))), \
                    mock.patch.object(package_cache, "package_manifest_schema_version",
                                      return_value=3), \
                    mock.patch.object(package_cache, "write_local_title_input_identity",
                                      side_effect=OSError(28, "No space left on device")):
                with self.assertRaises(OSError):
                    nk_cli._package_cache_check(state)
            self.assertEqual(
                (target_dir / "package.json").read_text(encoding="utf-8"), '{"previous": true}'
            )

    def test_a_new_build_that_cannot_write_its_record_puts_the_previous_package_back(self) -> None:
        """A build that fails at its last step, the title's identity record, leaves the package
        the player had in place: it is not left aside in the cache under a previous-* name
        with the unrecorded new one in its place, and the build does not say the package is
        ready."""
        root = self.root.resolve() / "last-step"
        cache_dir = root / "cache" / "packages" / "TEST00001"
        build_dir, target_dir = root / "build", root / "packages" / "TEST00001"
        for folder, text in ((build_dir, '{"new": true}'), (target_dir, '{"previous": true}')):
            folder.mkdir(parents=True)
            (folder / "package.json").write_text(text, encoding="utf-8")
        cache_dir.mkdir(parents=True)
        # What stops the record in a real data folder: its folder's name is taken by a file.
        (root / package_cache.LOCAL_IDENTITIES_DIR).write_text("not a folder", encoding="ascii")
        reporter = mock.Mock(is_json_stdout=True)
        state = types.SimpleNamespace(
            args=types.SimpleNamespace(target="host"), build_dir=build_dir, cache_dir=cache_dir,
            cache_key={}, disc_id="TEST00001", entry_root=None, native_only=False,
            package_started=0.0, reporter=reporter, stage_observer=None, target_dir=target_dir,
            title_input_identity=self.identity, user_root=root, reuse_cache_stage=False,
            cache_stage_planner_accepted=False)
        with mock.patch.object(package_cache, "validate_package_cache", return_value=(True, "")), \
                self.assertRaises(OSError):
            nk_cli._package_promote(state)
        self.assertEqual((target_dir / "package.json").read_text(encoding="utf-8"),
                         '{"previous": true}')
        self.assertEqual([path.name for path in cache_dir.iterdir()], [], "nothing left aside")
        self.assertEqual([path.name for path in target_dir.parent.iterdir()], ["TEST00001"])
        self.assertNotIn(mock.call("package", "PASS", mock.ANY), reporter.report.call_args_list)

    def test_a_reused_package_is_called_ready_only_once_its_record_is_written(self) -> None:
        """The package is already built and only its identity record is written again: when
        that write fails, the build has not said "package PASS" before it fails."""
        root = self.root.resolve() / "reused"
        cache_dir = root / "cache" / "packages" / "TEST00001"
        target_dir = root / "packages" / "TEST00001"
        for folder in (cache_dir, target_dir):
            folder.mkdir(parents=True)
        (target_dir / "package.json").write_text('{"current": true}', encoding="utf-8")
        (root / package_cache.LOCAL_IDENTITIES_DIR).write_text("not a folder", encoding="ascii")
        key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
        reporter = mock.Mock(is_json_stdout=True)
        state = types.SimpleNamespace(
            actual_hash="a" * 64,
            args=mock.Mock(target="host", enhancement_package=None, experimental_60hz=False,
                           code_hook_package=None, ace_cull=False, instruction_trace=False,
                           aot_stage_dir=None),
            cache_dir=cache_dir, cached_header=None, disc_id="TEST00001",
            entry={"title_id": "synthetic-allegrex-v1"}, manifest={},
            manifest_cache_path=root / "manifest.json", module_dir=None,
            reporter=reporter, stage_observer=None, title_input_identity=self.identity,
            user_root=root,
        )
        with mock.patch.object(nk_cli, "_select_enhancement_package",
                               return_value=(None, target_dir)), \
                mock.patch.object(nk_cli, "_current_package_cache_key", return_value=key), \
                mock.patch.object(package_cache, "package_cache_key", return_value=key), \
                mock.patch.object(package_cache, "compare_cache_keys",
                                  return_value=types.SimpleNamespace(action="reuse", reasons=[])), \
                mock.patch.object(package_cache, "validate_package_cache",
                                  return_value=(True, "")), \
                mock.patch.object(package_cache, "package_manifest_schema_version",
                                  return_value=3), \
                self.assertRaises(OSError):
            nk_cli._package_cache_check(state)
        self.assertNotIn(mock.call("package", "PASS", mock.ANY), reporter.report.call_args_list)
        self.assertEqual([call for call in reporter.log.call_args_list
                          if "PACKAGE_REUSED" in str(call)], [])
        self.assertEqual((target_dir / "package.json").read_text(encoding="utf-8"),
                         '{"current": true}')

    def test_a_failed_export_message_never_undoes_a_recorded_package(self) -> None:
        """#4660: telling the player where an Android export is comes after its identity
        record is written, so a failing log write leaves the new package, whose record
        is on disk, in place rather than pairing it with the previous package."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            cache_dir = root / "cache" / "packages" / "ABCD12345"
            key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
            entry_package = package_cache.cache_entry_root(cache_dir, key) / "package"
            entry_package.mkdir(parents=True)
            (entry_package / "package.json").write_text('{"new": true}', encoding="utf-8")
            target_dir = nk_cli.android_export_root(root, "ABCD12345") / "packages" / "ABCD12345"
            target_dir.mkdir(parents=True)
            (target_dir / "package.json").write_text('{"previous": true}', encoding="utf-8")
            reporter = mock.Mock(is_json_stdout=True)

            def log(message: str) -> None:
                # Only the Android announcement fails, so no later log line can stand in for it.
                if message.startswith("ANDROID_EXPORT:"):
                    raise OSError(28, "No space left on device")

            reporter.log.side_effect = log
            state = types.SimpleNamespace(
                actual_hash="a" * 64,
                args=mock.Mock(target="android", enhancement_package=None,
                               experimental_60hz=False, code_hook_package=None,
                               ace_cull=False, instruction_trace=False, aot_stage_dir=None),
                cache_dir=cache_dir, cached_header=None, disc_id="ABCD12345",
                entry={"title_id": "synthetic-allegrex-v1"}, manifest={},
                manifest_cache_path=root / "manifest.json", module_dir=None,
                reporter=reporter, stage_observer=None,
                title_input_identity={"disc": {"id": "ABCD12345", "disc_version": None}},
                user_root=root,
            )
            written: list[Path] = []
            with mock.patch.object(nk_cli, "_select_enhancement_package",
                                   return_value=(None, root / "packages" / "ABCD12345")), \
                    mock.patch.object(nk_cli, "_current_package_cache_key", return_value=key), \
                    mock.patch.object(package_cache, "validate_package_cache",
                                      side_effect=lambda path, **_kw: (
                                          (False, "stale") if Path(path) == target_dir
                                          else (True, ""))), \
                    mock.patch.object(package_cache, "package_manifest_schema_version",
                                      return_value=3), \
                    mock.patch.object(package_cache, "write_local_title_input_identity",
                                      side_effect=lambda base, _identity: written.append(
                                          Path(base))):
                with self.assertRaises(OSError):
                    nk_cli._package_cache_check(state)
            self.assertTrue(reporter.log.call_args.args[0].startswith("ANDROID_EXPORT:"))
            self.assertEqual(written, [nk_cli.android_export_root(root, "ABCD12345")])
            self.assertEqual(
                (target_dir / "package.json").read_text(encoding="utf-8"), '{"new": true}'
            )

    def test_locked_package_folder_rename_is_retried_then_named(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "staging"
            source.mkdir()
            target = Path(tmp) / "ABCD12345"
            real_replace = os.replace
            failures = [PermissionError(13, "Access is denied")] * 2

            def flaky_replace(src, dst):
                if failures:
                    raise failures.pop()
                real_replace(src, dst)

            waits: list[float] = []
            with mock.patch.object(nk_cli.os, "replace", side_effect=flaky_replace):
                nk_cli._replace_package_folder(source, target, sleeper=waits.append,
                                               delays=(0.1, 0.2, 0.3))
            self.assertTrue(target.is_dir())
            self.assertEqual(waits, [0.1, 0.2])

            other = Path(tmp) / "other"
            other.mkdir()
            waits.clear()
            with mock.patch.object(nk_cli.os, "replace",
                                   side_effect=PermissionError(13, "Access is denied")):
                with self.assertRaisesRegex(nk_cli.PackageBuildError, "PACKAGE_FOLDER_LOCKED"):
                    nk_cli._replace_package_folder(other, Path(tmp) / "dest",
                                                   sleeper=waits.append, delays=(0.1,))
            self.assertEqual(waits, [0.1])
            self.assertTrue(other.is_dir(), "the staged folder is left for cleanup, not lost")

    def test_sharing_violation_is_retried_and_other_errors_are_not(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "staging"
            source.mkdir()
            target = Path(tmp) / "ABCD12345"
            real_replace = os.replace
            sharing_violation = OSError(13, "The process cannot access the file")
            sharing_violation.winerror = 32  # type: ignore[attr-defined]
            failures = [sharing_violation]

            def flaky_replace(src, dst):
                if failures:
                    raise failures.pop()
                real_replace(src, dst)

            waits: list[float] = []
            with mock.patch.object(nk_cli.os, "replace", side_effect=flaky_replace):
                nk_cli._replace_package_folder(source, target, sleeper=waits.append,
                                               delays=(0.1, 0.2))
            self.assertTrue(target.is_dir())
            self.assertEqual(waits, [0.1])

            other = Path(tmp) / "other"
            other.mkdir()
            waits.clear()
            with mock.patch.object(nk_cli.os, "replace",
                                   side_effect=FileNotFoundError(2, "missing")):
                with self.assertRaises(FileNotFoundError):
                    nk_cli._replace_package_folder(other, Path(tmp) / "dest",
                                                   sleeper=waits.append, delays=(0.1,))
            self.assertEqual(waits, [])

    def test_build_promotion_rides_out_a_lock_and_restores_on_give_up(self) -> None:
        """The build's own promotion retries like the cache path (#1286 item 3)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache_dir = root / "cache"
            cache_dir.mkdir()
            target = root / "packages" / "ABCD12345"
            target.mkdir(parents=True)
            (target / "package.json").write_text('{"previous": true}', encoding="utf-8")
            staging = root / "packages" / ".ABCD12345.staging-1"
            staging.mkdir()
            (staging / "package.json").write_text('{"new": true}', encoding="utf-8")
            real_replace = os.replace
            failures = [PermissionError(13, "[WinError 5] Access is denied")]

            def flaky_staging_replace(src, dst):
                if Path(src) == staging and failures:
                    raise failures.pop()
                real_replace(src, dst)

            waits: list[float] = []
            real_helper = nk_cli._replace_package_folder

            def windows_retry(source, destination):
                # The Windows retry schedule on any host, with the waits recorded.
                return real_helper(source, destination, sleeper=waits.append, delays=(0.1,))

            with mock.patch.object(nk_cli.os, "replace", side_effect=flaky_staging_replace), \
                    mock.patch.object(nk_cli, "_replace_package_folder", side_effect=windows_retry):
                backup = nk_cli._swap_in_package_folder(staging, target, cache_dir)
            self.assertEqual(waits, [0.1])
            self.assertEqual((target / "package.json").read_text(encoding="utf-8"), '{"new": true}')
            self.assertIsNotNone(backup)
            self.assertEqual((backup / "package.json").read_text(encoding="utf-8"),
                             '{"previous": true}')

            staging.mkdir()
            (staging / "package.json").write_text('{"newer": true}', encoding="utf-8")

            def locked_staging_replace(src, dst):
                if Path(src) == staging:
                    raise PermissionError(13, "[WinError 5] Access is denied")
                real_replace(src, dst)

            waits.clear()
            with mock.patch.object(nk_cli.os, "replace", side_effect=locked_staging_replace), \
                    mock.patch.object(nk_cli, "_replace_package_folder", side_effect=windows_retry):
                with self.assertRaisesRegex(nk_cli.PackageBuildError, "PACKAGE_FOLDER_LOCKED"):
                    nk_cli._swap_in_package_folder(staging, target, cache_dir)
            self.assertEqual(waits, [0.1])
            # The package that was in place before stays in place.
            self.assertEqual((target / "package.json").read_text(encoding="utf-8"), '{"new": true}')

    def test_planner_promotion_waits_for_a_program_that_reads_the_new_files(self) -> None:
        """#5694: a scanner holds a file of the finished package open for a moment, which
        on Windows refuses the rename of its folder; the package still arrives."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "workspace"
            workspace.mkdir()
            (workspace / "game.exe").write_bytes(b"new")
            destination = root / "package"
            destination.mkdir()
            (destination / "game.exe").write_bytes(b"previous")
            real_copytree = shutil.copytree
            scans: list[threading.Timer] = []

            def scanned_copytree(source, target, **options):
                copied = real_copytree(source, target, **options)
                for folder in (Path(target), destination):
                    handle = open(folder / "game.exe", "rb")
                    scans.append(threading.Timer(0.3, handle.close))
                    scans[-1].start()
                return copied

            try:
                with mock.patch.object(title_codegen_plan.shutil, "copytree",
                                       side_effect=scanned_copytree):
                    title_codegen_plan._promote_package(workspace, destination)
            finally:
                for scan in scans:
                    scan.join()
            self.assertEqual(len(scans), 2)
            self.assertEqual((destination / "game.exe").read_bytes(), b"new")
            self.assertEqual(sorted(p.name for p in root.iterdir()), ["package", "workspace"])

    def test_planner_promotion_that_stays_locked_keeps_the_previous_package(self) -> None:
        """#5694: after the last try the build names the reason, and the package that was
        there stays."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "workspace"
            workspace.mkdir()
            (workspace / "game.exe").write_bytes(b"new")
            destination = root / "package"
            destination.mkdir()
            (destination / "game.exe").write_bytes(b"previous")
            real_replace = os.replace
            tries: list[str] = []

            def locked_replace(source, target):
                if ".staging-" in Path(source).name:
                    tries.append(Path(source).name)
                    raise PermissionError(13, "Access is denied")
                real_replace(source, target)

            with mock.patch.object(package_cache, "FOLDER_RENAME_RETRY_DELAYS_S", (0.0, 0.0)), \
                    mock.patch.object(package_cache.os, "replace", side_effect=locked_replace):
                with self.assertRaises(title_codegen_plan.PackageRouteError) as raised:
                    title_codegen_plan._promote_package(workspace, destination)
            self.assertEqual(len(tries), 3)
            self.assertEqual(raised.exception.code, "PACKAGE_FOLDER_LOCKED")
            self.assertIn("Windows kept the new package folder in use", str(raised.exception))
            self.assertEqual((destination / "game.exe").read_bytes(), b"previous")
            self.assertEqual(sorted(p.name for p in root.iterdir()), ["package", "workspace"])
            # The player shows the planner's sentence, not only an exit code.
            stderr = f"note\n{raised.exception.code}: {raised.exception}\n"
            self.assertEqual(
                nk_cli._package_build_failure_message(stderr, 2, root / "build.log"),
                f"PACKAGE_FOLDER_LOCKED: {raised.exception}",
            )

    def _stop_swap(self, root: Path, stop: str, *, cached=False, export=False) -> tuple[Path, Path]:
        cache = root / "cache"
        cache.mkdir(parents=True)
        disc = "TEST00001"
        base = nk_cli.android_export_root(root, disc) if export else root
        target = base / "packages" / disc
        target.parent.mkdir(parents=True)
        package_cache.write_local_title_input_identity(base, self.identity)
        self._completed_package(str(target))
        with mock.patch.dict(self.identity["main_executable"], sha256="6" * 64), \
                mock.patch.dict(self.inputs["executable"], sha256="6" * 64):
            self._completed_package(str(root / "new"))
        self._interrupt(root, target, stop, cached)
        return target, cache

    def _interrupt(self, root: Path, target: Path, stop: str, cached=False) -> None:
        child = multiprocessing.get_context("spawn").Process(
            target=_stop_package_build, args=(root, target, stop, cached))
        child.start()
        child.join()
        self.assertEqual(child.exitcode, 71)

    def _assert_pair(self, target: Path, expected: str) -> None:
        # nk_title_manifest.c, package_validate_current_identity: the full record must agree.
        record = package_cache.read_local_title_input_identity(target.parents[1], target.name)
        self.assertIsNotNone(record)
        self.assertEqual(record["main_executable"]["sha256"], expected * 64)
        valid, reason = package_cache.validate_package_cache(target, expected_title_identity=record)
        self.assertTrue(valid, reason)

    def test_interrupted_rebuild(self) -> None:
        for cached in (False, True):
            for stop in ("before backup", "after backup", "before record", "after record", "after note"):
                with self.subTest(stop=stop, cached=cached):
                    root = self.root / f"{cached}-{stop}"
                    target, cache = self._stop_swap(root, stop, cached=cached, export=cached)
                    pending = list(cache.glob("pending-*"))
                    nk_cli._restore_interrupted_swap(target, cache)
                    self._assert_pair(target, "6" if stop in ("after record", "after note") else "2")
                    self.assertEqual(len(pending), int(stop != "after note"))
                    self.assertFalse(list(cache.glob("pending-*")))
                    self.assertIsNone(nk_cli._restore_interrupted_swap(target, cache))
                    # A complete new package: the one before it becomes the previous version (#6344).
                    kept = cache / "rollback" / "packages" / target.name
                    self.assertEqual(kept.is_dir(), stop in ("after record", "after note") and not cached)
                    if kept.is_dir():
                        old = package_cache.read_bounded_json(kept / "package.json")["title_input_identity"]
                        self.assertEqual(old["main_executable"]["sha256"], "2" * 64)
                        self.assertFalse(list(cache.glob("previous-*")))

    def test_interrupted_rebuild_after_the_record_was_replaced(self) -> None:
        target, cache = self._stop_swap(self.root, "before backup")
        nk_cli._restore_interrupted_swap(target, cache)
        build = self.root / "new"
        package = package_cache.read_bounded_json(build / "package.json")

        def cancel():
            package_cache.write_local_title_input_identity(self.root, package["title_input_identity"])
            raise KeyboardInterrupt

        with self.assertRaises(KeyboardInterrupt):
            nk_cli._promote_cache_entry(build, target, cache, package["cache"]["key"],
                                        self.root, target.name, record=cancel)
        self._assert_pair(target, "6")
        nk_cli._restore_interrupted_swap(target, cache)
        self._assert_pair(target, "6")

    def test_interrupted_rebuild_ignores_a_later_clock(self) -> None:
        target, cache = self._stop_swap(self.root, "after backup")
        decoy = cache / "previous-TEST00001-9999999999999999999"
        shutil.copytree(next(cache.glob("previous-*")), decoy)
        nk_cli._restore_interrupted_swap(target, cache)
        self._assert_pair(target, "2")
        self.assertTrue(decoy.is_dir())

    def test_interrupted_rebuild_with_a_damaged_new_image(self) -> None:
        target, cache = self._stop_swap(self.root, "after record")
        (target / "synthetic_image.bin").unlink()
        for stop in ("restore record", "restore folder", "restore done"):
            self._interrupt(self.root, target, stop)
        nk_cli._restore_interrupted_swap(target, cache)
        self.assertFalse(list(cache.glob("pending-*")))
        self._assert_pair(target, "2")

    def test_an_unclear_interrupted_rebuild_never_stops_the_next_one(self) -> None:
        def snapshot(folder):
            return {p: p.read_bytes() if p.is_file() else None for p in folder.rglob("*")}

        for fault in ("foreign package", "foreign record", "bad note", "broken backup", "occupied"):
            with self.subTest(fault=fault):
                root = self.root / fault
                target, cache = self._stop_swap(root, "before record")
                backup = next(cache.glob("previous-*"))
                note = next(cache.glob("pending-*"))
                if fault == "foreign package":
                    target.rename(root / "elsewhere")
                    shutil.copytree(root / "elsewhere", target)
                elif fault == "foreign record":
                    with mock.patch.dict(self.identity["disc"], disc_version="3.00"):
                        package_cache.write_local_title_input_identity(root, self.identity)
                elif fault == "bad note":
                    swap = package_cache.read_bounded_json(note)
                    swap["backup"] = "../" + backup.name
                    note.write_text(json.dumps(swap), encoding="utf-8")
                elif fault == "broken backup":
                    (backup / "synthetic.exe").write_bytes(b"broken")
                else:
                    backup.with_name(backup.name.replace("previous-", "uncommitted-")).mkdir()

                before = snapshot(root)
                self.assertIsNone(nk_cli._restore_interrupted_swap(target, cache))
                del before[note]
                self.assertEqual(snapshot(root), before)

    def test_a_linked_note_is_refused_and_not_followed(self) -> None:
        target, cache = self._stop_swap(self.root, "after backup")
        note = next(cache.glob("pending-*"))
        real = nk_cli._is_link
        with mock.patch.object(nk_cli, "_is_link", lambda path: Path(path) == note or real(path)):
            with self.assertRaises(nk_cli.PackageBuildError):
                nk_cli._restore_interrupted_swap(target, cache)
        self.assertTrue(note.is_file())
        self.assertEqual(len(list(cache.glob("previous-*"))), 1)
        nk_cli._restore_interrupted_swap(target, cache)
        self._assert_pair(target, "2")

    def test_a_damaged_record_is_replaced_by_the_next_build(self) -> None:
        cache, entry, target = self._promotion_fixture(self.root, whole=True)
        disc = target.name
        package_cache.local_title_input_identity_path(self.root, disc).write_text("{", encoding="utf-8")
        recorded = []
        self._promote_with_record(self.root, cache, entry, target, lambda: recorded.append(disc))
        self.assertEqual(recorded, [disc])
        self.assertFalse(list(cache.glob("pending-*")))

    def test_a_drive_that_renumbers_moved_folders_still_gets_its_package(self) -> None:
        """FAT: the file ID is the place of the folder's entry, so each move changes it."""
        def by_place(folder):
            return f"1:{zlib.crc32(os.fsencode(folder))}" if Path(folder).is_dir() else None

        cache, entry, target = self._promotion_fixture(self.root, whole=True)
        recorded = []
        with mock.patch.object(nk_cli, "_swap_folder_id", by_place):
            self.assertFalse(nk_cli._renames_keep_folder_ids(cache))
            self._promote_with_record(self.root, cache, entry, target,
                                      lambda: recorded.append(target.name))
        self.assertEqual(recorded, [target.name])
        self.assertEqual((target / "package.json").read_text(encoding="utf-8"), '{"new": true}')
        self.assertFalse(list(cache.glob("pending-*")) + list(cache.glob("probe-*")))
        self.assertTrue(nk_cli._renames_keep_folder_ids(cache))

    def test_legacy_restore_skips_a_damaged_newer_backup(self) -> None:
        cache = self.root / "cache"
        cache.mkdir()
        target = self.root / "packages" / "TEST00001"
        package_cache.write_local_title_input_identity(self.root, self.identity)
        good, _ = self._completed_package("cache/previous-TEST00001-100")
        bad = cache / "previous-TEST00001-200"
        shutil.copytree(good, bad)
        (bad / "synthetic_image.bin").unlink()
        with mock.patch.dict(self.identity["disc"], disc_version="2.00"):
            other, _ = self._completed_package("cache/previous-TEST00001-300")
        restored = nk_cli._restore_interrupted_swap(target, cache)
        self.assertEqual(Path(os.fspath(restored)), good)
        self.assertTrue(other.is_dir())
        self._assert_pair(target, "2")
        self.assertTrue(bad.is_dir())
        target.rename(self.root / "kept")
        self.assertIsNone(nk_cli._restore_interrupted_swap(target, cache))
        self.assertFalse(target.exists())
        self.assertTrue(bad.is_dir())

    def test_next_build_restores_a_package_an_interrupted_swap_left_aside(self) -> None:
        """A build stopped between the swap's two renames leaves the old package in the
        cache folder; the next build puts the newest one back before anything else, so
        a cancelled rebuild (the player's Rebuild all) never loses a package that played."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache_dir = root / "cache"
            cache_dir.mkdir()
            target = root / "packages" / "ABCD12345"
            target.parent.mkdir(parents=True)
            for stamp, marker in ((100, "older"), (200, "newest")):
                backup = cache_dir / f"previous-ABCD12345-{stamp}"
                self.installed_package(root, backup, marker)
            (cache_dir / "previous-ABCD12345-notes").mkdir()
            restored = nk_cli._restore_interrupted_swap(target, cache_dir)
            # Path(os.fspath(..)) re-parses the text: MSYS2's Python joins iterdir() children with
            # a backslash under a forward-slash parent, and two such Paths of one folder compare unequal.
            self.assertEqual(Path(os.fspath(restored)), cache_dir / "previous-ABCD12345-200")
            self.assertEqual((target / "marker").read_text(encoding="utf-8"), "newest")
            self.assertFalse((cache_dir / "previous-ABCD12345-200").exists())
            # A package in place is never replaced by a backup. The one left becomes the version
            # the player can go back to (#6344).
            self.assertIsNone(nk_cli._restore_interrupted_swap(target, cache_dir))
            self.assertEqual((target / "marker").read_text(encoding="utf-8"), "newest")
            kept = cache_dir / "rollback" / "packages" / target.name
            self.assertEqual((kept / "marker").read_text(encoding="utf-8"), "older")

    def test_an_interrupted_swap_is_restored_only_into_its_own_variant(self) -> None:
        """Every package variant of a disc shares one cache folder: a backup an
        interrupted enhanced build left aside is never moved into the authentic
        package's folder, and goes back into the enhanced one."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache_dir = root / "cache" / "packages" / "ABCD12345"
            cache_dir.mkdir(parents=True)
            authentic = root / "packages" / "ABCD12345"
            enhanced = root / "packages" / "ABCD12345-enhanced-hd"
            self.installed_package(root, enhanced, "enhanced", enhanced=True)
            staging = root / "staging"
            staging.mkdir()
            (staging / "package.json").write_text("enhanced, rebuilt", encoding="utf-8")
            real_helper = nk_cli._replace_package_folder

            def stopped_after_the_first_rename(source, destination):
                if Path(source) == staging:
                    raise KeyboardInterrupt  # the build stops between the two renames
                return real_helper(source, destination)

            with mock.patch.object(nk_cli, "_replace_package_folder",
                                   side_effect=stopped_after_the_first_rename):
                with self.assertRaises(KeyboardInterrupt):
                    nk_cli._swap_in_package_folder(staging, enhanced, cache_dir)
            self.assertFalse(enhanced.exists())

            self.assertIsNone(nk_cli._restore_interrupted_swap(authentic, cache_dir))
            self.assertFalse(authentic.exists(), "another variant's package was moved in")
            restored = nk_cli._restore_interrupted_swap(enhanced, cache_dir)
            self.assertIsNotNone(restored)
            self.assertEqual((enhanced / "marker").read_text(encoding="utf-8"),
                             "enhanced")

    def test_restore_recreates_a_removed_packages_folder(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache_dir = root / "cache"
            self.installed_package(root, cache_dir / "previous-ABCD12345-300", "kept")
            target = root / "packages" / "ABCD12345"
            self.assertFalse(target.parent.exists())
            restored = nk_cli._restore_interrupted_swap(target, cache_dir)
            # Re-parsed as above: MSYS2's Python gives iterdir() children a backslash join.
            self.assertEqual(Path(os.fspath(restored)), cache_dir / "previous-ABCD12345-300")
            self.assertEqual((target / "marker").read_text(encoding="utf-8"), "kept")

    def test_restore_passes_over_a_linked_or_unreadable_backup(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache_dir = root / "cache"
            good = cache_dir / "previous-ABCD12345-100"
            unreadable = cache_dir / "previous-ABCD12345-200"
            outside = root / "outside"
            for folder in (unreadable, outside):
                folder.mkdir(parents=True)
            self.installed_package(root, good, "good")
            _link_folder(cache_dir / "previous-ABCD12345-300", outside)
            lstat = Path.lstat

            def deny(path: Path) -> os.stat_result:
                if path.name == unreadable.name:
                    raise PermissionError(13, "Permission denied")
                return lstat(path)

            target = root / "packages" / "ABCD12345"
            with mock.patch.object(Path, "lstat", deny):
                self.assertIsNotNone(nk_cli._restore_interrupted_swap(target, cache_dir))
            self.assertEqual((target / "marker").read_text(encoding="utf-8"), "good")

    def test_an_unreadable_cache_folder_stops_the_restore_by_name(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache_dir = root / "cache"
            cache_dir.mkdir()
            target = root / "packages" / "ABCD12345"
            with mock.patch.object(Path, "iterdir", side_effect=PermissionError("denied")):
                with self.assertRaisesRegex(nk_cli.PackageBuildError,
                                            "PACKAGE_RESTORE_UNREADABLE"):
                    nk_cli._restore_interrupted_swap(target, cache_dir)

    def test_first_byte_lock_is_exclusive_until_released(self) -> None:
        # The build and library locks share this one OS lock primitive.
        with tempfile.TemporaryDirectory() as tmp:
            lock_path = Path(tmp) / "shared.lock"
            with open(lock_path, "a+b") as holder, open(lock_path, "a+b") as contender:
                nk_cli._try_lock_file(holder)
                with self.assertRaises(OSError):
                    nk_cli._try_lock_file(contender)
                nk_cli._unlock_file(holder)
                nk_cli._try_lock_file(contender)
                nk_cli._unlock_file(contender)

    def test_a_lock_folder_is_accepted_under_a_root_spelled_through_a_link(self) -> None:
        # A root may be given unresolved (a short 8.3 TEMP, or a link); the lock folder resolves to the
        # real path, so the containment check must resolve the root too or it refuses a folder inside it.
        with tempfile.TemporaryDirectory() as tmp:
            real = Path(tmp) / "real"
            real.mkdir()
            link = Path(tmp) / "link"
            try:
                os.symlink(real, link, target_is_directory=True)
            except (OSError, NotImplementedError):
                self.skipTest("symbolic links are unavailable on this host")
            handle = nk_cli._open_user_lock_file(link, "build-package-ABCD12345.lock", "Build lock")
            handle.close()
            self.assertTrue((real / "locks" / "build-package-ABCD12345.lock").is_file())

    def test_a_child_that_escapes_the_root_through_dotdot_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "root"
            root.mkdir()
            inside = nk_cli._require_child(root, root / "locks", "Build lock folder")
            self.assertEqual(inside, (root / "locks").resolve())
            with self.assertRaisesRegex(nk_cli.PackageBuildError,
                                        "Build lock folder escaped the per-user data directory"):
                nk_cli._require_child(root, root / "locks" / ".." / ".." / "elsewhere",
                                      "Build lock folder")

    def test_a_sibling_folder_of_the_root_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "root"
            sibling = Path(tmp) / "root-sibling"
            root.mkdir()
            sibling.mkdir()
            for child in (sibling, sibling / "locks", Path(tmp)):
                with self.subTest(child=child.name):
                    with self.assertRaisesRegex(nk_cli.PackageBuildError,
                                                "Build lock folder escaped the per-user data directory"):
                        nk_cli._require_child(root, child, "Build lock folder")

    def test_an_answer_with_the_extended_prefix_is_compared_in_one_form(self) -> None:
        r"""#6012: while another build makes the folder, Windows answers with a \\?\ prefix.

        The paths are Windows ones on every host; each resolves to the answer it is given."""
        class Answers(PureWindowsPath):
            answer = ""

            def resolve(self, strict: bool = False) -> PureWindowsPath:
                return PureWindowsPath(self.answer)

        def check(root_answer: str, child_answer: str) -> str:
            root, child = Answers("root"), Answers("child")
            root.answer, child.answer = root_answer, child_answer
            return str(nk_cli._require_child(cast(Path, root), cast(Path, child), "SDL3 cache"))

        drive, share = "C:\\Data\\nk", "\\\\server\\share\\nk"
        long_drive, long_share = "\\\\?\\C:\\Data\\nk", "\\\\?\\UNC\\server\\share\\nk"
        for root, child in ((drive, drive), (drive, long_drive), (long_drive, drive),
                            (long_drive, long_drive), (share, share), (share, long_share),
                            (share, long_share.replace("UNC", "unc")),
                            (long_share, share), (long_share, long_share)):
            with self.subTest(root=root, child=child):
                # The answer keeps the root's form, so no prefix reaches a build tool.
                self.assertEqual(check(root, child + "\\cache\\sdl3"), root + "\\cache\\sdl3")
                self.assertEqual(check(root, child), root)
        # Outside stays outside in every form.
        for root in (drive, long_drive, share, long_share):
            for child in ("C:\\Data", "C:\\Data\\nk-other\\sdl3", "D:\\Data\\nk\\sdl3",
                          "\\\\?\\C:\\Data", "\\\\?\\C:\\Data\\nk-other\\sdl3", "\\\\?\\D:\\Data\\nk\\sdl3",
                          "\\\\server\\other\\nk\\sdl3", "\\\\?\\UNC\\server\\other\\nk\\sdl3",
                          "\\\\?\\UNC\\C:\\Data\\nk\\sdl3", "\\\\?\\server\\share\\nk\\sdl3",
                          "\\\\.\\C:\\Data\\nk\\sdl3",
                          "\\\\?\\Volume{01234567-0000-0000-0000-000000000000}\\nk\\sdl3"):
                with self.subTest(root=root, child=child), \
                        self.assertRaisesRegex(nk_cli.PackageBuildError,
                                               "SDL3 cache escaped the per-user data directory"):
                    check(root, child)
        # After the prefix these are names of their own; without it they lead elsewhere.
        for name in ("..\\elsewhere", "cache\\..\\..\\elsewhere", "cache.", "cache "):
            for root in (drive, share):
                prefixed = long_drive if root == drive else long_share
                with self.subTest(root=root, name=name), \
                        self.assertRaisesRegex(nk_cli.PackageBuildError, "escaped"):
                    check(root, prefixed + "\\" + name)

    def test_a_link_inside_the_root_that_points_outside_it_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "root"
            outside = Path(tmp) / "outside"
            root.mkdir()
            outside.mkdir()
            link = root / "locks"
            _link_folder(link, outside)
            for child in (link, link / "build.lock"):
                with self.subTest(child=child.name):
                    with self.assertRaisesRegex(nk_cli.PackageBuildError,
                                                "Build lock folder escaped the per-user data directory"):
                        nk_cli._require_child(root, child, "Build lock folder")

    def test_second_build_of_a_title_is_refused_while_one_runs(self) -> None:
        import argparse
        import contextlib
        import io

        with tempfile.TemporaryDirectory() as tmp:
            user_root = Path(tmp) / "user-data"
            user_root.mkdir()
            with nk_cli._package_build_lock(user_root, "ABCD12345") as first:
                self.assertTrue(first)
                with nk_cli._package_build_lock(user_root, "ABCD12345") as second:
                    self.assertFalse(second)
                with nk_cli._package_build_lock(user_root, "WXYZ54321") as other_title:
                    self.assertTrue(other_title)
                progress = Path(tmp) / "progress.jsonl"
                args = argparse.Namespace(
                    disc_id="abcd12345", user_data_root=user_root, module_dir=None,
                    psp_header=None, instruction_trace=False,
                    register_local_compatibility_record=False,
                    progress_json=progress, log_file=None,
                )
                stderr = io.StringIO()
                with mock.patch.object(nk_cli, "_build_package") as build, \
                        contextlib.redirect_stderr(stderr):
                    status = nk_cli.cmd_build_package(args)
                self.assertEqual(status, 2)
                build.assert_not_called()
                self.assertIn("BUILD_ALREADY_RUNNING: ABCD12345 is already being built.",
                              stderr.getvalue())
                events = [json.loads(line)
                          for line in progress.read_text(encoding="utf-8").splitlines()]
                self.assertEqual(events[-1]["status"], "FAIL")
                self.assertIn("BUILD_ALREADY_RUNNING", events[-1]["message"])
            # Released with the first build: the next one starts.
            with mock.patch.object(nk_cli, "_build_package", return_value=0) as build:
                self.assertEqual(nk_cli.cmd_build_package(args), 0)
            build.assert_called_once()

    def test_cache_entry_paths_fit_a_default_windows_install(self) -> None:
        """Walkthrough blocker #4: the deepest cache path stays under MAX_PATH.

        A 32-character user name under AppData, the longest disc ID, and the
        longest name a package build writes inside an entry
        (.build-package-XXXXXXXX/.title-config-<64 hex>)."""
        # Joined from parts: tracked files name no real user-profile root (test_workspace_paths, #368).
        user_root = "\\".join(("C:", "Users", "u" * 32, "AppData", "Local", "Nakagawa", "data"))
        key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
        entry = package_cache.cache_entry_root(
            "\\".join((user_root, "cache", "packages", "UCUS98701")), key)
        deepest = str(entry) + "\\.build-package-xxxxxxxx\\.title-config-" + "c" * 64
        self.assertLess(len(deepest), 240, deepest)
        self.assertEqual(entry.name, package_cache.cache_entry_key(key))
        self.assertEqual(len(entry.name), 16)
        other = {"aot": {"digest": "a" * 64}, "native": {"digest": "c" * 64}}
        self.assertNotEqual(package_cache.cache_entry_key(other), entry.name)

    def test_the_launcher_checks_the_longest_name_of_a_build(self) -> None:
        """#6040, #6050: package_builder_path_problem (src/player/package_builder.c) refuses a data folder
        before any tool starts. It spells the longest name itself: the settings stamp in the package's folder, or
        in the one that _promote_package fills beside it when Make could not build in the package's folder."""
        source = (ROOT / "src/player/package_builder.c").read_text(encoding="utf-8")
        check = source.split("const char *package_builder_path_problem(", 1)[1].split("\n}\n", 1)[0]
        with mock.patch.object(tempfile, "mkdtemp", side_effect=InterruptedError) as made, \
                self.assertRaises(InterruptedError):
            title_codegen_plan._promote_package(self.root / "work", self.root / "package")
        self.assertIn("TITLE_CONFIG_STAMP := $(TITLE_CONFIG_DIR)/.title-config-$(TITLE_CONFIG_IDENTITY)\n",
                      read_makefile(ROOT))
        key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
        root = self.root.resolve()
        entry = package_cache.cache_entry_root(package_cache.cache_root(root, "TEST00001"), key)
        folders = re.search(r'package_folder_suits_make\(build\) \? "([^"]*)" : "([^"]*)";', check)
        spelled = re.search(r'int longest = snprintf\(stamp, sizeof\(stamp\),\s*"([^"]*)"', check)
        assert folders is not None and spelled is not None
        self.assertEqual(folders.groups(), ("package", made.call_args.kwargs["prefix"] + "0" * 8))
        for folder in folders.groups():
            longest = entry.parent / ("0" * len(entry.name)) / folder / (
                ".title-config-" + "0" * hashlib.sha256().digest_size * 2)
            self.assertEqual(spelled[1] % (root.as_posix(), "TEST00001", folder, 0), longest.as_posix())

        # The launcher and the planner agree on the paths that Make can build in.
        suits = source.split("static bool package_folder_suits_make(", 1)[1].split("\n}\n", 1)[0]
        special = re.search(r'strchr\("((?:[^"\\]|\\.)*)", \*c\)', suits)
        room = re.search(r"strlen\(path\) \+ (\d+)u >= (\d+)u", suits)
        assert special is not None and room is not None
        with mock.patch.object(os, "name", "nt"), mock.patch.object(sys, "platform", "win32"):
            unsafe = {chr(code) for code in range(0x21, 0x7f)
                      if title_codegen_plan._make_unsafe("C:/d" + chr(code))}
            others = [title_codegen_plan._make_unsafe("C:/d" + char) for char in (" ", "\t", "\u00e9")]
            last = int(room[2]) - int(room[1]) - 1
            long = [title_codegen_plan._too_long_for_make("d" * length) for length in (last, last + 1)]
        self.assertEqual(set(special[1].replace('\\"', '"')), unsafe)
        self.assertEqual(set(title_codegen_plan._MAKE_UNSAFE_PATH_CHARS), unsafe)
        self.assertEqual(others, [True] * 3)
        self.assertEqual(long, [False, True])

    def test_cache_cleanup_is_bounded_and_preserves_protected_entry(self) -> None:
        cache_root = package_cache.cache_root(self.root / "user-data", "TEST00001")
        entries_root = cache_root / "entries"
        legacy = entries_root / ("a" * 64) / ("1" * 64) / "package"
        legacy.mkdir(parents=True)
        entries = []
        for index, key in enumerate(("1" * 16, "2" * 16, "3" * 16)):
            entry = entries_root / key
            (entry / "package").mkdir(parents=True)
            os.utime(entry, (index + 1, index + 1))
            entries.append(entry)
        removed, remaining = package_cache.prune_cache(
            cache_root,
            max_entries=2,
            protected_entry=entries[0],
        )
        self.assertEqual(removed, 1)
        self.assertEqual(remaining, 2)
        self.assertTrue(entries[0].is_dir())
        self.assertFalse(entries[1].is_dir())
        self.assertTrue(entries[2].is_dir())
        self.assertFalse((entries_root / ("a" * 64)).exists(),
                         "the old two-level layout is dropped")
        with self.assertRaises(package_cache.PackageCacheError):
            package_cache.cache_entry_limit({package_cache.CACHE_LIMIT_ENV: "0"})

    def test_cache_cleanup_preserves_all_package_entries_and_one_previous(self) -> None:
        cache_root = package_cache.cache_root(self.root / "user-data", "TEST00001")
        entries_root = cache_root / "entries"
        entries = []
        for index in range(6):
            entry = entries_root / f"{index + 1:016x}"
            (entry / "package").mkdir(parents=True)
            os.utime(entry, (index + 1, index + 1))
            entries.append(entry)

        active = (entries[0], entries[2], entries[4])
        removed, remaining = package_cache.prune_cache(
            cache_root,
            max_entries=len(active) + 1,
            protected_entries=active,
        )

        self.assertEqual(removed, 2)
        self.assertEqual(remaining, len(active) + 1)
        for entry in active:
            self.assertTrue(entry.is_dir(), entry)
        self.assertTrue(entries[5].is_dir(), "the newest unreferenced entry is the one previous build kept")
        self.assertFalse(entries[1].exists())
        self.assertFalse(entries[3].exists())

    @contextlib.contextmanager
    def _real_link(self, path: Path) -> Iterator[None]:
        """Path moved away, with a real link in its place: a junction on Windows."""
        moved = self.root.resolve() / "moved"
        path.rename(moved)
        _link_folder(path, moved)
        try:
            yield
        finally:
            if sys.platform == "win32":
                path.rmdir()
            else:
                path.unlink()
            moved.rename(path)

    @contextlib.contextmanager
    def _junction_mark(self, path: Path) -> Iterator[None]:
        """Path with the mark that Windows gives a junction, which is_symlink() does not know."""
        lstat = Path.lstat

        def marked(checked: Path) -> Any:
            # MSYS2's Python writes a resolved path with other separators.
            if os.path.normpath(checked) == os.path.normpath(path):
                return types.SimpleNamespace(st_mode=stat.S_IFDIR, st_reparse_tag=JUNCTION_TAG)
            return lstat(checked)

        with mock.patch.object(Path, "lstat", marked):
            yield

    def test_cache_cleanup_leaves_linked_folders_alone(self) -> None:
        """#5447: a junction is a link too. Nothing is pruned through one."""
        for link in (self._junction_mark, self._real_link):
            cache_root = package_cache.cache_root(self.root / link.__name__, "TEST00001")
            for name, prune, keep_one in (
                ("entries", package_cache.prune_cache, {"max_entries": 1}),
                ("aot-stages", package_cache.prune_aot_stages, {"max_previous": 1}),
            ):
                parent = cache_root / name
                folders = [parent / (digit * 16) for digit in "123"]
                for index, folder in enumerate(folders):
                    folder.mkdir(parents=True)
                    os.utime(folder, (index + 1, index + 1))
                with self.subTest(name, link=link.__name__):
                    with link(cache_root):
                        self.assertEqual(prune(cache_root, **keep_one), (0, 0))
                    with link(parent):
                        self.assertEqual(prune(cache_root, **keep_one), (0, 0))
                    with link(folders[0]):
                        self.assertEqual(prune(cache_root, **keep_one), (1, 1),
                                         "a linked folder is not one of the cache's")
                    self.assertEqual([folder.is_dir() for folder in folders], [True, False, True])

            objects = package_cache.ObjectCache(self.root / link.__name__ / "objects")
            source = self.root / "a.o"
            source.write_bytes(b"object bytes")
            key = "1" * 64
            self.assertTrue(objects.store(key, source))
            with self.subTest("object folder", link=link.__name__), link(objects.path_for(key).parent):
                self.assertEqual(objects.entries(), [])
                self.assertEqual((objects.size(), objects.prune(0), objects.clear()), (0, 0, 0))
                # What cleanup cannot see is not read or written either, so it cannot grow.
                self.assertFalse(objects.fetch(key, self.root / "b.o"))
                self.assertFalse(objects.store("11" + "2" * 62, source))
            self.assertEqual([path.resolve() for path in objects.entries()], [objects.path_for(key).resolve()])

    def test_an_object_cache_moved_to_another_drive_keeps_its_limit(self) -> None:
        """The user may link the cache's own folder: reads, writes and cleanup all go through."""
        source = self.root / "a.o"
        source.write_bytes(b"object bytes")
        keys = [digit * 64 for digit in "1234"]
        for link in (self._junction_mark, self._real_link):
            objects = package_cache.ObjectCache(self.root.resolve() / link.__name__ / "objects")
            objects.root.mkdir(parents=True)
            with self.subTest(link=link.__name__), link(objects.root):
                for index, key in enumerate(keys):
                    self.assertTrue(objects.store(key, source))
                    os.utime(objects.path_for(key), (index + 1, index + 1))
                old = objects.path_for(keys[0]).with_suffix(".o")
                old.write_bytes(b"an object without a digest")
                size = objects.path_for(keys[0]).stat().st_size
                self.assertEqual(objects.size(), 4 * size + old.stat().st_size)
                self.assertEqual(objects.prune(2 * size), 3)
                self.assertEqual(objects.size(), 2 * size)
                self.assertFalse(objects.fetch(keys[0], self.root / "b.o"))
                self.assertTrue(objects.fetch(keys[3], self.root / "b.o"))
                self.assertEqual(objects.clear(), 2)
                self.assertEqual([path for path in objects.root.rglob("*") if path.is_file()], [])

    def test_package_walks_refuse_linked_folders(self) -> None:
        """#5447: a Windows junction has a directory mode and a mount point reparse tag."""
        for link in (self._junction_mark, self._real_link):
            package, key = self._completed_package(link.__name__)
            staging = self.root / (link.__name__ + "-copy")
            for folder in (package, package / "assets"):
                with link(folder):
                    with self.subTest("validate", folder=folder):
                        self.assertFalse(package_cache.validate_package_cache(package)[0])
                        self.assertFalse(package_cache.validate_completion_manifest(package)[0])
                    if folder != package:
                        with self.subTest("resolve", folder=folder), self.assertRaises(package_cache.PackageCacheError):
                            package_cache._resolve_within(package, "assets/nested.bin")
                    with self.subTest("record", folder=folder), self.assertRaises(package_cache.PackageCacheError):
                        package_cache.write_completion_manifest(package, key, title_input_identity=self.identity)
                    with self.subTest("size", folder=folder), self.assertRaises(nk_cli.PackageBuildError):
                        nk_cli._package_tree_file_bytes(package)
                    with self.subTest("outputs", folder=folder), self.assertRaises(nk_cli.PackageBuildError):
                        nk_cli._package_build_output_paths(package)
                    with self.subTest("copy", folder=folder), self.assertRaises(nk_cli.PackageBuildError):
                        nk_cli._copy_package_tree_with_space_diagnostics(package, staging / folder.name, self.root, 0)
                    with self.subTest("no copy", folder=folder):
                        self.assertFalse((staging / folder.name / "assets" / "nested.bin").exists())
            stage, key = self._aot_stage(link.__name__ + "-stage")
            with self.subTest("stage", link=link.__name__), link(stage):
                self.assertEqual(self._stage_decision(stage, key).code, package_cache.AOT_STAGE_RECORD_MISSING)

    def test_cleanup_rechecks_folders_after_listing_build_outputs(self) -> None:
        for link in (self._junction_mark, self._real_link):
            root = self.root / link.__name__
            folder = root / "staged-inputs" / "nested"
            for parent in (folder, folder.parent):
                folder.mkdir(parents=True, exist_ok=True)
                with self.subTest("empty", parent=parent), link(parent):
                    nk_cli._remove_package_build_outputs(root, "test", frozenset())
                    self.assertTrue(folder.is_dir())
            with self.subTest("root", root=root), link(root), self.assertRaises(nk_cli.PackageBuildError):
                nk_cli._remove_package_build_outputs(root, "test", frozenset())
            folder.mkdir(parents=True, exist_ok=True)
            output = folder / "file.o"
            output.write_bytes(b"keep")
            outputs = nk_cli._package_build_output_paths(root)
            with self.subTest("listed", link=link.__name__), link(folder.parent):
                with self.assertRaises(nk_cli.PackageBuildError):
                    nk_cli._remove_package_build_outputs(root, "test", outputs)
                self.assertEqual(output.read_bytes(), b"keep")

    def test_linked_module_cache_is_never_emptied(self) -> None:
        from test_iso_parity import build_plain_mips_elf

        for link in (self._junction_mark, self._real_link):
            cache = self.root / link.__name__
            modules = cache / "modules"
            modules.mkdir(parents=True)
            keep = modules / "old.prx"
            keep.write_bytes(b"keep")
            manifest = {"modules": [{"role": "guest-prx", "required": True, "name": "new.prx"}]}
            (cache / "new.prx").write_bytes(build_plain_mips_elf())
            with self.subTest(link=link.__name__), link(modules):
                with self.assertRaisesRegex(nk_cli.PackageBuildError, "link"):
                    nk_cli._copy_optional_modules(self.root / "unused.iso", manifest, cache, cache)
                self.assertEqual(keep.read_bytes(), b"keep")

    def test_android_library_cache_refuses_a_linked_folder(self) -> None:
        from test_android_build import _arm64_library, _fake_apk

        apk = _fake_apk(self.root / "app.apk", {nk_cli.ANDROID_APK_SDL3_MEMBER: _arm64_library()})
        folder = nk_cli._android_sdl3_from_apk(apk, self.root)
        for link in (self._junction_mark, self._real_link):
            with self.subTest(link=link.__name__), link(folder), self.assertRaises(nk_cli.PackageBuildError):
                nk_cli._android_sdl3_from_apk(apk, self.root)

    def test_source_digest_follows_a_linked_source_folder_and_no_link_below(self) -> None:
        """Make compiles through a linked src, src/rt or mk, so a changed file there makes a new package."""
        for link in (self._junction_mark, self._real_link):
            root = self.root / link.__name__
            self._digest_tree(root)
            for relative, name, counts in (
                ("mk", "extra.mk", True), ("src/rt", "extra.h", True), ("src", "rt/other.h", True),
                ("third_party", "stb/extra.h", True), ("assets", "vfpu/extra.bin", True),
                ("src/rt/sub", "extra.h", False), ("assets/vfpu", "more.bin", False),
            ):
                folder = root / relative
                (folder / name).parent.mkdir(parents=True, exist_ok=True)
                plain = package_cache.source_tree_digest(root)
                with self.subTest(folder=folder), link(folder):
                    linked = package_cache.source_tree_digest(root)
                    if counts:
                        self.assertEqual(linked, plain, "the same files behind a link")
                    (folder / name).write_bytes(b"changed")
                    self.assertEqual(package_cache.source_tree_digest(root) != linked, counts)

    def test_a_file_where_a_folder_belongs_makes_the_package_invalid(self) -> None:
        package, _ = self._completed_package("damaged")
        (package / "assets").rename(self.root / "moved-assets")
        (package / "assets").write_bytes(b"a file")
        self.assertFalse(package_cache.is_link(package / "assets" / "nested.bin"))
        self.assertFalse(package_cache.validate_package_cache(package)[0])

    def test_title_identity_is_not_written_into_a_linked_folder(self) -> None:
        for link in (self._junction_mark, self._real_link):
            user_root = self.root.resolve() / link.__name__
            path = package_cache.write_local_title_input_identity(user_root, self.identity)
            for folder in (path.parent, path.parent.parent):
                with self.subTest("read", folder=folder), link(folder):
                    self.assertIsNone(package_cache.read_local_title_input_identity(user_root, path.parent.name))
            path.unlink()
            for folder in (path.parent, path.parent.parent):
                with self.subTest(folder.name, link=link.__name__), link(folder):
                    # Inside the data folder, so only the link check can refuse it.
                    with self.assertRaisesRegex(package_cache.PackageCacheError, "is a link"):
                        package_cache.write_local_title_input_identity(user_root, self.identity)
                self.assertFalse(path.exists())

    def test_installed_packages_behind_a_link_stop_the_cleanup(self) -> None:
        user_root = self.root.resolve() / "user-data"
        cache_root = package_cache.cache_root(user_root, "TEST00001")
        key = self.key()
        entry = package_cache.cache_entry_root(cache_root, key)
        entry.mkdir(parents=True)
        package = user_root / "packages" / "TEST00001"
        package.mkdir(parents=True)
        document = package / "package.json"
        document.write_text(package_cache.canonical_json({
            "format": "nakagawa-aot-package", "schema_version": 3, "cache": {"key": key},
        }), encoding="utf-8")
        stages = {package_cache.aot_stage_cache_key(key)}
        references = nk_cli._installed_package_cache_references
        self.assertEqual(references(cache_root), ({entry}, stages))
        export = nk_cli.android_export_root(user_root, "TEST00001")
        export.mkdir(parents=True)
        for link in (self._junction_mark, self._real_link):
            for path in (cache_root.parent.parent, cache_root.parent, cache_root, package.parent, package,
                         export, export.parent, export.parent.parent):
                with self.subTest(path.name, link=link.__name__), link(path):
                    self.assertIsNone(references(cache_root))
            with self.subTest("entry", link=link.__name__), link(entry):
                self.assertEqual(references(cache_root), (set(), stages))
        with self._junction_mark(document):
            self.assertIsNone(references(cache_root))

        # A folder that cannot be looked at may be a link: nothing is pruned, and the build goes on.
        with mock.patch.object(Path, "lstat", side_effect=PermissionError(13, "Permission denied")), \
                mock.patch.object(package_cache, "prune_cache") as prune, \
                contextlib.redirect_stdout(io.StringIO()) as output:
            nk_cli._prune_package_cache(cache_root)
        prune.assert_not_called()
        self.assertIn("CACHE_PRUNE_SKIPPED", output.getvalue())

    def test_cheat_variant_is_never_authentic(self) -> None:
        folder, _, _ = self._runtime_v3_package("patched")
        options = {"cheat_stock_sha256": "a" * 64}
        key = self.key(codegen_options=options)
        cache = package_cache.cache_metadata(key, options)
        path = folder / "package.json"
        package = json.loads(path.read_text(encoding="utf-8"))
        package["cache"] = cache
        path.write_text(package_cache.canonical_json(package), encoding="utf-8")
        (folder / "build-report.json").write_text(_aot_gap_report(cache, 0), encoding="utf-8")
        package_cache.write_completion_manifest(folder, key, title_input_identity=self.identity)
        valid, reason = package_cache.validate_package_cache(folder)
        self.assertTrue(valid, reason)
        valid, reason = package_cache.validate_package_cache(folder, require_authentic=True)
        self.assertFalse(valid)
        self.assertIn("authentic", reason)

    def test_runtime_package_v3_validates_without_generated_objects(self) -> None:
        package_dir, key, cache = self._new_package_dir("runtime-v3")
        package_path = package_dir / "package.json"
        package = json.loads(package_path.read_text(encoding="utf-8"))
        package["schema_version"] = 3
        package["generated_objects"] = []
        package_path.write_text(package_cache.canonical_json(package), encoding="utf-8")
        (package_dir / "synthetic_recomp.o").unlink()
        (package_dir / "build-report.json").write_text(
            _aot_gap_report(cache, 0), encoding="utf-8"
        )
        package_cache.write_completion_manifest(
            package_dir, key, title_input_identity=self.identity,
        )

        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)

        self.assertTrue(valid, reason)

    def _runtime_v3_package(self, name: str) -> tuple[Path, dict, dict]:
        package_dir, key, cache = self._new_package_dir(name)
        package_path = package_dir / "package.json"
        package = json.loads(package_path.read_text(encoding="utf-8"))
        package["schema_version"] = 3
        package["generated_objects"] = []
        package_path.write_text(package_cache.canonical_json(package), encoding="utf-8")
        (package_dir / "build-report.json").write_text(
            _aot_gap_report(cache, 0), encoding="utf-8"
        )
        return package_dir, key, cache

    def test_experimental_package_stages_its_exact_build_manifest(self) -> None:
        """The production package stage carries the planner input through cleanup and hashing;
        the fixture supplies compiled artifacts, so this needs no Android SDK or device."""
        manifest = json.loads((ROOT / "assets/titles/display-smoke.json").read_text(encoding="utf-8"))
        manifest["id"] = self.identity["manifest"]["id"]
        manifest["game_name"] = "synthetic"
        manifest_path = self.root / "manifest.json"
        manifest_bytes = (nk_cli.title_manifest.canonical_json(manifest) + "\n").encode("utf-8")
        manifest_path.write_bytes(manifest_bytes)
        self.inputs["manifest"]["sha256"] = hashlib.sha256(manifest_bytes).hexdigest()
        for experimental in (False, True):
            with self.subTest(experimental=experimental):
                package_dir, key, _cache = self._runtime_v3_package(f"manifest-{experimental}")
                state = types.SimpleNamespace(
                    actual_hash=self.inputs["executable"]["sha256"], build_dir=package_dir,
                    cache_key=key, entry={"title_id": manifest["id"], "is_experimental": experimental},
                    manifest=manifest, manifest_cache_path=manifest_path, module_dir=None,
                    reporter=mock.Mock(), stage_observer=None, title_input_identity=self.identity,
                    args=types.SimpleNamespace(target="android"), cache_stage_dir=None,
                )
                with mock.patch("make_app_icon.read_version", return_value="1.2.3-dev"):
                    nk_cli._package_validate(state)
                builder = package_dir / "builder.txt"
                self.assertRegex(builder.read_text(), r"^v1\.2\.3-dev \d{4}-\d\d-\d\d$")
                record = package_cache.read_bounded_json(package_dir / "completion-manifest.json")
                self.assertIn({"path": "builder.txt", "sha256": package_cache.sha256_file(builder)},
                              record["artifacts"])
                packaged = package_dir / "title-manifest.json"
                self.assertEqual(packaged.exists(), experimental)
                if experimental:
                    self.assertEqual(packaged.read_bytes(), manifest_bytes)
                    completion = package_cache.read_bounded_json(package_dir / "completion-manifest.json")
                    artifact = next(item for item in completion["artifacts"]
                                    if item["path"] == "title-manifest.json")
                    self.assertEqual(artifact["sha256"], self.inputs["manifest"]["sha256"])
                valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
                self.assertTrue(valid, reason)
        # A file changed after the planner hashed it must not get a fresh completion record.
        manifest_path.write_bytes(manifest_bytes + b" ")
        with self.assertRaisesRegex(nk_cli.PackageBuildError, "manifest differs from the build input"):
            nk_cli._package_validate(state)

    def test_an_android_export_with_makes_stamps_writes_the_exported_file(self) -> None:
        """#5428: the stamps every Make build leaves were packaged, and the exported file's name
        rule refuses a dot file, so no build wrote <disc>.nkandroid."""
        disc = self.identity["disc"]["id"]
        manifest = json.loads((ROOT / "assets/titles/display-smoke.json").read_text(encoding="utf-8"))
        manifest["id"] = self.identity["manifest"]["id"]
        manifest["game_name"] = "synthetic"
        package_dir, key, _cache = self._runtime_v3_package("android-stamps")
        self._write_build_outputs(package_dir)
        stamps = (f".flight-identity-{'0' * 40}-none", ".recomp-trace-0", ".app-identity-title",
                  ".a-stamp-no-list-names")
        for name in stamps:
            self.assertTrue((package_dir / name).is_file(), name)
        nk_cli._package_validate(types.SimpleNamespace(
            actual_hash=self.inputs["executable"]["sha256"], build_dir=package_dir,
            cache_key=key, entry={"title_id": manifest["id"], "is_experimental": False},
            manifest=manifest, manifest_cache_path=None, module_dir=None,
            reporter=mock.Mock(), stage_observer=None, title_input_identity=self.identity,
            args=types.SimpleNamespace(target="android"), cache_stage_dir=None,
        ))
        completion = package_cache.read_bounded_json(package_dir / "completion-manifest.json")
        listed = {item["path"] for item in completion["artifacts"]}
        for name in stamps:
            with self.subTest(listed=name):
                self.assertNotIn(name, listed)

        export = nk_cli.android_export_root(self.root / "user", disc)
        target_dir = export / "packages" / disc
        shutil.copytree(package_dir, target_dir)
        package_cache.write_local_title_input_identity(export, self.identity)
        reporter = mock.Mock(is_json_stdout=True)
        nk_cli._announce_android_export(target_dir, reporter)
        logged = [call.args[0] for call in reporter.log.call_args_list]
        self.assertTrue((export / f"{disc}.nkandroid").is_file(), logged)

    def _write_build_outputs(self, package_dir: Path) -> None:
        for name, text in {
            "synthetic_recomp.c": "generated C",
            "synthetic_recomp_1.c": "generated C chunk",
            "synthetic_recomp.d": "dependency",
            "synthetic.map": "link map",
            "link-objects.rsp": "response",
            "synthetic_recomp_opt.mk": "make rules",
            "synthetic_recomp_funcs.h": "generated header",
            "synthetic_imports.toml": "imports",
            "synthetic_recomp_coverage.json": '{"total": {"functions": 3}}',
            "synthetic_recomp_stubs.txt": "stub report",
            "codegen_profile.json": "{}",
            "runtime_profile.json": "{}",
            ".codegen-profile-12345678": "stamp",
            f".flight-identity-{'0' * 40}-none": "stamp",
            ".recomp-trace-0": "stamp",
            ".app-identity-title": "stamp",
            ".a-stamp-no-list-names": "stamp",
        }.items():
            (package_dir / name).write_text(text, encoding="utf-8")
        staged_inputs = package_dir / "staged-inputs"
        staged_inputs.mkdir()
        (staged_inputs / "selected.elf").write_bytes(b"staged input")

    def _stage_runtime_files(self, package_dir: Path) -> None:
        """What nk_cli stages after the build: runtime files and guest modules whose
        disc names carry build-output suffixes."""
        (package_dir / "SDL3.dll").write_bytes(b"runtime dll")
        modules = package_dir / "modules"
        modules.mkdir()
        for name in ("guest.prx", "STAGE.MAP", "overlay.d", "boot.o", "title.rc", "menu.c", ".dot.prx"):
            (modules / name).write_bytes(b"guest module " + name.encode())
        assets = package_dir / "assets"
        assets.mkdir()
        (assets / "font.rsp").write_bytes(b"runtime asset")

    def test_runtime_package_cleanup_removes_only_what_the_build_wrote(self) -> None:
        package_dir, key, _cache = self._runtime_v3_package("runtime-cleanup")
        self._write_build_outputs(package_dir)
        build_outputs = nk_cli._package_build_output_paths(package_dir)
        self._stage_runtime_files(package_dir)

        stage_dir = package_cache.aot_stage_root(self.root / "cache", key)
        stage = nk_cli._cache_aot_stage(
            package_dir, build_outputs, stage_dir, key, self.identity, "synthetic",
            planner_accepted=False,
        )
        removed, _removed_bytes = nk_cli._trim_runtime_package(
            package_dir, "synthetic", stage, build_outputs
        )
        package_cache.write_completion_manifest(
            package_dir, key, title_input_identity=self.identity
        )
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)

        self.assertGreater(removed, 0)
        self.assertTrue(valid, reason)
        for name in ("guest.prx", "STAGE.MAP", "overlay.d", "boot.o", "title.rc", "menu.c", ".dot.prx"):
            self.assertTrue((package_dir / "modules" / name).is_file(),
                            f"guest module {name} was removed as a build output")
        self.assertTrue((package_dir / "assets" / "font.rsp").is_file())
        for name in ("synthetic.exe", "synthetic_image.bin", "synthetic_recomp_stubs.txt",
                     "SDL3.dll"):
            self.assertTrue((package_dir / name).is_file(), name)
        for name in (
            "synthetic_recomp.o", "synthetic_recomp.c", "synthetic_recomp_1.c",
            "synthetic_recomp.d", "synthetic.map", "link-objects.rsp",
            "synthetic_recomp_opt.mk", "synthetic_recomp_funcs.h", "synthetic_imports.toml",
            "synthetic_recomp_coverage.json", "codegen_profile.json",
            "runtime_profile.json", ".codegen-profile-12345678", ".app-identity-title",
            ".a-stamp-no-list-names",
        ):
            self.assertFalse((package_dir / name).exists(), name)
        self.assertFalse((package_dir / "staged-inputs").exists())

        # The stage holds the generated code, coverage report included, recorded once.
        self.assertEqual(stage, stage_dir)
        for name in ("synthetic_recomp.c", "synthetic_recomp_1.c", "synthetic_recomp_opt.mk",
                     "synthetic_recomp_coverage.json"):
            self.assertTrue((stage_dir / name).is_file(), name)
        for name in ("runtime_profile.json", ".codegen-profile-12345678",
                     "synthetic_recomp.d", "synthetic_recomp.o"):
            self.assertFalse((stage_dir / name).exists(), name)
        self.assertTrue((package_dir / "synthetic_image.bin").samefile(
            stage_dir / "synthetic_image.bin"))
        decision = package_cache.evaluate_aot_stage(
            stage_dir, key,
            required_paths=title_codegen_plan._aot_required_outputs("synthetic"),
        )
        self.assertTrue(decision.accepted, decision.detail)

    def test_reused_stage_keeps_the_static_coverage_report(self) -> None:
        package_dir, key, _cache = self._runtime_v3_package("coverage-source")
        self._write_build_outputs(package_dir)
        stage_dir = package_cache.aot_stage_root(self.root / "cache", key)
        nk_cli._cache_aot_stage(
            package_dir, nk_cli._package_build_output_paths(package_dir), stage_dir,
            key, self.identity, "synthetic", planner_accepted=False,
        )
        rebuild = self.root / "rebuild"
        decision = title_codegen_plan._accept_aot_stage(stage_dir, key, rebuild, "synthetic")
        self.assertTrue(decision.accepted, decision.detail)
        self.assertEqual(
            title_codegen_plan._read_static_coverage(rebuild / "synthetic_recomp_coverage.json"),
            {"functions": 3},
        )

    def test_a_stage_another_program_holds_costs_no_finished_build(self) -> None:
        """#5694: the copy of the generated code only makes a later rebuild faster."""
        package_dir, key, _cache = self._runtime_v3_package("held-stage")
        self._write_build_outputs(package_dir)
        build_outputs = nk_cli._package_build_output_paths(package_dir)
        stage_dir = package_cache.aot_stage_root(self.root / "cache", key)
        real_replace = os.replace

        def replace(source, target) -> None:
            if Path(target) == stage_dir:
                tries.append(target)
                raise PermissionError(13, "Access is denied")
            real_replace(source, target)

        tries: list[object] = []
        out = io.StringIO()
        with (
            mock.patch.object(package_cache, "FOLDER_RENAME_RETRY_DELAYS_S", (0.0, 0.0)),
            mock.patch.object(package_cache.os, "replace", side_effect=replace),
            contextlib.redirect_stdout(out),
        ):
            stage = nk_cli._cache_aot_stage(
                package_dir, build_outputs, stage_dir, key, self.identity, "synthetic",
                planner_accepted=False,
            )
        self.assertIsNone(stage)
        self.assertEqual(len(tries), 3)
        self.assertIn("AOT_STAGE_NOT_CACHED: another program kept", out.getvalue())
        self.assertEqual(list(stage_dir.parent.iterdir()), [], "nothing half-made stays")
        nk_cli._trim_runtime_package(package_dir, "synthetic", stage, build_outputs)
        package_cache.write_completion_manifest(
            package_dir, key, title_input_identity=self.identity)
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)
        for name in ("synthetic.exe", "synthetic_image.bin", "synthetic_recomp_stubs.txt"):
            self.assertTrue((package_dir / name).is_file(), name)

    def test_a_stage_another_program_holds_stops_a_3ds_build_with_that_reason(self) -> None:
        """#5694 and Build for 3DS: that route has its generated code nowhere but in the stage,
        so it stops there, and it says that another program had the folder in use."""
        package_dir, key, _cache = self._runtime_v3_package("held-3ds-stage")
        stage_dir = package_cache.aot_stage_root(self.root / "cache", key)
        real_replace = os.replace

        def replace(source, target) -> None:
            if Path(target) == stage_dir:
                tries.append(target)
                raise PermissionError(13, "Access is denied")
            real_replace(source, target)

        def generate(_state, generated: Path, _environment) -> int:
            shutil.copytree(package_dir, generated)
            self._write_build_outputs(generated)
            return 0

        tries: list[object] = []
        state = types.SimpleNamespace(
            manifest={"game_name": "synthetic"}, manifest_cache_path=None, actual_hash="2" * 64,
            module_dir=None, cached_header=None, title_input_identity=self.identity,
            cache_dir=self.root / "cache", user_root=self.root, reporter=mock.Mock(),
        )
        with (
            mock.patch.object(nk_cli, "_current_package_cache_key", return_value=key),
            mock.patch.object(nk_cli, "_generate_aot_stage", side_effect=generate),
            mock.patch.object(package_cache, "FOLDER_RENAME_RETRY_DELAYS_S", (0.0, 0.0)),
            mock.patch.object(package_cache.os, "replace", side_effect=replace),
            contextlib.redirect_stdout(io.StringIO()),
            self.assertRaises(nk_cli.PackageBuildError) as stopped,
        ):
            nk_cli._n3ds_generated_code(state, {})
        self.assertEqual(len(tries), 3)
        self.assertIn("PACKAGE_FOLDER_LOCKED: ", str(stopped.exception))
        self.assertIn("Wait a moment, then build again.", str(stopped.exception))
        self.assertNotIn("did not write every generated-code file", str(stopped.exception))
        self.assertEqual(list(stage_dir.parent.iterdir()), [], "nothing half-made stays")

    def test_damaged_or_refused_stage_is_replaced_never_re_signed(self) -> None:
        for planner_accepted in (True, False):
            with self.subTest(planner_accepted=planner_accepted):
                package_dir, key, _cache = self._runtime_v3_package(
                    f"damaged-{planner_accepted}")
                self._write_build_outputs(package_dir)
                build_outputs = nk_cli._package_build_output_paths(package_dir)
                stage_dir = package_cache.aot_stage_root(
                    self.root / f"cache-{planner_accepted}", key)
                nk_cli._cache_aot_stage(
                    package_dir, build_outputs, stage_dir, key, self.identity,
                    "synthetic", planner_accepted=False,
                )
                # Damage after the record: one chunk rewritten, one deleted.
                (stage_dir / "synthetic_recomp.c").unlink()
                (stage_dir / "synthetic_recomp.c").write_text("tampered", encoding="utf-8")
                (stage_dir / "synthetic_recomp_1.c").unlink()
                before = package_cache.evaluate_aot_stage(
                    stage_dir, key,
                    required_paths=title_codegen_plan._aot_required_outputs("synthetic"),
                )
                self.assertFalse(before.accepted)

                nk_cli._cache_aot_stage(
                    package_dir, build_outputs, stage_dir, key, self.identity,
                    "synthetic", planner_accepted=planner_accepted,
                )

                self.assertEqual((stage_dir / "synthetic_recomp.c").read_text(encoding="utf-8"),
                                 "generated C")
                self.assertTrue((stage_dir / "synthetic_recomp_1.c").is_file())
                after = package_cache.evaluate_aot_stage(
                    stage_dir, key,
                    required_paths=title_codegen_plan._aot_required_outputs("synthetic"),
                )
                self.assertTrue(after.accepted, after.detail)

    def test_intact_stage_the_planner_accepted_is_not_rewritten(self) -> None:
        package_dir, key, _cache = self._runtime_v3_package("intact")
        self._write_build_outputs(package_dir)
        build_outputs = nk_cli._package_build_output_paths(package_dir)
        stage_dir = package_cache.aot_stage_root(self.root / "cache", key)
        nk_cli._cache_aot_stage(
            package_dir, build_outputs, stage_dir, key, self.identity, "synthetic",
            planner_accepted=False,
        )
        record = (stage_dir / package_cache.COMPLETION_MANIFEST).read_bytes()
        with mock.patch.object(nk_cli.package_cache, "write_completion_manifest") as write:
            nk_cli._cache_aot_stage(
                package_dir, build_outputs, stage_dir, key, self.identity, "synthetic",
                planner_accepted=True,
            )
        write.assert_not_called()
        self.assertEqual((stage_dir / package_cache.COMPLETION_MANIFEST).read_bytes(), record)

    def test_runtime_package_validation_requires_every_shipped_guest_module(self) -> None:
        module_bytes = b"guest module"
        module = {"name": "STAGE.MAP", "load_address": "0x08900000",
                  "sha256": hashlib.sha256(module_bytes).hexdigest()}
        self.inputs["modules"] = [module]
        self.identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="2" * 64,
            modules=[{"name": module["name"], "sha256": module["sha256"]}],
            disc_id="TEST00001",
            region="TEST",
            disc_version="1.00",
            param_sfo={"DISC_ID": "TEST00001", "DISC_VERSION": "1.00"},
            container=dict(self.identity["container"]),
        )
        package_dir, key, _cache = self._runtime_v3_package("modules")
        modules = package_dir / "modules"
        modules.mkdir()
        (modules / "STAGE.MAP").write_bytes(module_bytes)
        package = json.loads((package_dir / "package.json").read_text(encoding="utf-8"))
        package_cache.write_completion_manifest(
            package_dir, key, title_input_identity=self.identity
        )
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertTrue(valid, reason)
        nk_cli._require_packaged_modules(package_dir, package)
        for link in (self._junction_mark, self._real_link):
            with self.subTest(link=link.__name__), link(modules), self.assertRaises(nk_cli.PackageBuildError):
                nk_cli._require_packaged_modules(package_dir, package)

        (modules / "STAGE.MAP").unlink()
        package_cache.write_completion_manifest(
            package_dir, key, title_input_identity=self.identity
        )
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=key)
        self.assertFalse(valid)
        self.assertIn("modules/STAGE.MAP", reason)
        with self.assertRaisesRegex(nk_cli.PackageBuildError, "modules/STAGE.MAP"):
            nk_cli._require_packaged_modules(package_dir, package)

    def test_aot_stage_cache_key_is_shared_across_native_rebuilds(self) -> None:
        cache_root = package_cache.cache_root(self.root / "user-data", "TEST00001")
        first = self.key()
        second = self.key(compiler="gcc:updated")
        self.assertNotEqual(first["native"]["digest"], second["native"]["digest"])
        self.assertEqual(
            package_cache.aot_stage_root(cache_root, first),
            package_cache.aot_stage_root(cache_root, second),
        )

    def test_player_cache_pruning_keeps_all_installed_package_entries(self) -> None:
        user_root = self.root / "user-data"
        cache_root = package_cache.cache_root(user_root, "TEST00001")
        packages_root = user_root / "packages"
        packages_root.mkdir(parents=True)
        keys = [self.key(compiler=f"gcc:installed-{index}") for index in range(2)]
        installed_entries = []
        for index, key in enumerate(keys):
            entry = package_cache.cache_entry_root(cache_root, key)
            (entry / "package").mkdir(parents=True)
            os.utime(entry, (index + 1, index + 1))
            installed_entries.append(entry)
            package_dir = packages_root / (
                "TEST00001" if index == 0 else "TEST00001-enhanced-variant"
            )
            package_dir.mkdir()
            (package_dir / "package.json").write_text(
                package_cache.canonical_json({
                    "format": "nakagawa-aot-package",
                    "schema_version": 3,
                    "cache": {"key": key},
                }),
                encoding="utf-8",
            )
            stage = package_cache.aot_stage_root(cache_root, key)
            stage.mkdir(parents=True, exist_ok=True)

        stage_root = cache_root / "aot-stages"
        previous_stages = []
        for index in range(5):
            stage = stage_root / f"{index + 40:016x}"
            stage.mkdir(parents=True)
            os.utime(stage, (index + 40, index + 40))
            previous_stages.append(stage)

        for index in range(10):
            entry = cache_root / "entries" / f"{index + 20:016x}"
            (entry / "package").mkdir(parents=True)
            os.utime(entry, (index + 20, index + 20))

        nk_cli._prune_package_cache(cache_root)

        for entry in installed_entries:
            self.assertTrue(entry.is_dir(), entry)
        remaining = [entry for entry in (cache_root / "entries").iterdir() if entry.is_dir()]
        self.assertEqual(len(remaining), len(installed_entries) + 1)
        active_stage = package_cache.aot_stage_root(cache_root, keys[0])
        remaining_stages = [entry for entry in stage_root.iterdir() if entry.is_dir()]
        self.assertTrue(active_stage.is_dir())
        self.assertEqual(len(remaining_stages), 2)
        self.assertTrue(previous_stages[-1].is_dir())

    def test_cache_root_is_private_and_public_scope_rejects_tracked_cache(self) -> None:
        user_root = self.root / "user-data"
        cache = package_cache.cache_root(user_root, "test00001")
        self.assertTrue(cache.is_relative_to(user_root.resolve()))
        self.assertTrue(package_cache.cache_root_is_private(user_root, ROOT))
        self.assertFalse(package_cache.cache_root_is_private(ROOT / "cache", ROOT))
        self.assertIsNotNone(publish_audit._forbidden_path(
            "cache/packages/TEST00001/entries/key/package.json"
        ))

        repo = self.root / "repo"
        repo.mkdir()
        policy_path = repo / "policy.json"
        export_path = repo / "export.json"
        policy = {
            "name": "cache-test",
            "profile_version": "2.0.0",
            "min_tool_version": "0.4.0",
            "build_mode": "PUBLIC_SAFE=1",
            "default_disposition": "REJECT",
            "exclude_prefixes": [],
            "exclude_globs": [],
            "exclude_paths": [],
            "include_paths": [],
        }
        policy_path.write_text(json.dumps(policy), encoding="utf-8")
        export_path.write_text(
            json.dumps({
                "profile": policy["name"],
                "policy_sha256": publication_policy.canonical_digest(policy),
            }) + "\n",
            encoding="utf-8",
        )
        entry = publish_audit.GitEntry(
            "100644", "hash", "0", "cache/packages/TEST00001/package.json", "file"
        )
        findings = publish_audit.audit_entries(
            [entry],
            repo_root=repo,
            is_candidate_root=True,
            public_scope=True,
            policy_path=policy_path,
            export_path=export_path,
        )
        self.assertTrue(findings)
        self.assertTrue(any(finding.code in {"UNRESOLVED_PUBLIC", "POLICY_UNCLASSIFIED"} for finding in findings))
class BoundedJsonArtifactTests(unittest.TestCase):
    """Externally supplied package/cache JSON must fail closed and bounded.

    Every malformed case targets a production entry point and expects the
    named controlled error (BoundedJsonError, or the entry point's own named
    failure that embeds it) -- never a parser-implementation exception.
    """

    def _pkg(self, tmp: Path | str, name: str, payload: str) -> Path:
        package_dir = Path(tmp) / name
        package_dir.mkdir(parents=True)
        (package_dir / "package.json").write_text(payload, encoding="utf-8")
        return package_dir

    def _deep_text(self, depth: int, payload: str = '1') -> str:
        return '{"format": "nakagawa-aot-package", "n": ' + '{"n":' * depth + payload + '}' * depth + '}'

    def test_bounded_json_text_validator_checks_structure_without_parsing(self) -> None:
        self.assertIsNone(package_cache.validate_bounded_json_text('{"item": [1, 2]}'))
        with self.assertRaisesRegex(package_cache.BoundedJsonError, "nesting exceeds"):
            package_cache.validate_bounded_json_text('{"item": [1]}', max_depth=1)

    def test_object_separators_are_diagnosed_as_separators(self) -> None:
        with self.assertRaisesRegex(package_cache.BoundedJsonError, "comma separators"):
            package_cache.bounded_json_loads(
                '{"a":{"b":1,"c":2},"d":3}', max_members=10, max_items=1,
            )

    def test_nonfinite_numbers_fail_on_the_production_reader(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "numbers.json"
            for number in ("NaN", "Infinity", "-Infinity", "1e400", "-1e400"):
                with self.subTest(number=number):
                    path.write_text('{"value":' + number + '}', encoding="utf-8")
                    with self.assertRaisesRegex(package_cache.BoundedJsonError, "finite"):
                        package_cache.read_bounded_json(path)

    def test_oversized_integer_has_a_named_bounded_diagnosis(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "integer.json"
            path.write_text('{"value":' + "9" * 4301 + '}', encoding="utf-8")
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "integer.*digit") as caught:
                package_cache.read_bounded_json(path)
            self.assertLess(len(str(caught.exception)), 256)

    def test_integer_ceiling_is_independent_of_python_global_settings(self) -> None:
        # Disabling Python's optional global guard must not unbound this reader.
        with mock.patch.object(package_cache, "int", return_value=1, create=True) as conversion:
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "integer.*digit"):
                package_cache.bounded_json_loads("9" * 4301)
            conversion.assert_not_called()

    def test_supported_numeric_values_preserve_their_types(self) -> None:
        result = package_cache.bounded_json_loads('[0,-12,1.25,1e2,1e-2]')
        self.assertEqual(result, [0, -12, 1.25, 100.0, 0.01])
        self.assertEqual([type(item) for item in result], [int, int, float, float, float])

    def test_integer_at_digit_ceiling_is_accepted_with_either_sign(self) -> None:
        digits = "9" * package_cache.MAX_CACHE_JSON_INTEGER_DIGITS
        for sign in ("", "-"):
            with self.subTest(sign=sign):
                self.assertEqual(package_cache.bounded_json_loads(sign + digits), int(sign + digits))

    def test_valid_package_at_exact_byte_limit_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            package_dir = Path(tmp) / "at_limit"
            package_dir.mkdir()
            base = '{"format": "nakagawa-aot-package", "schema_version": 2, "pad": "'
            text = base + "A" * (package_cache.MAX_CACHE_JSON_BYTES - len(base) - 2) + '"}'
            self.assertEqual(len(text.encode("utf-8")), package_cache.MAX_CACHE_JSON_BYTES)
            (package_dir / "package.json").write_text(text, encoding="utf-8")
            (package_dir / "build-report.json").write_text("{}", encoding="utf-8")
            # Valid JSON at the exact ceiling parses; validation fails on contract
            # fields only, with no byte-limit or parse complaint.
            valid, reason = package_cache.validate_package_cache(package_dir)
            self.assertFalse(valid)
            self.assertNotIn("limit", reason)
            self.assertNotIn("unreadable", reason)

    def test_one_byte_over_limit_is_rejected_with_named_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            prefix = '{"format": "nakagawa-aot-package", "pad": "'
            pad = package_cache.MAX_CACHE_JSON_BYTES + 1 - len(prefix) - 2
            package_dir = self._pkg(tmp, "over", prefix + "A" * pad + '"}')
            size = (package_dir / "package.json").stat().st_size
            self.assertEqual(size, package_cache.MAX_CACHE_JSON_BYTES + 1)
            valid, reason = package_cache.validate_package_cache(package_dir)
            self.assertFalse(valid)
            self.assertIn("byte", reason)

    def test_growing_file_during_read_cannot_bypass_the_ceiling(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "growing.json"
            path.write_text("{}", encoding="utf-8")
            limit = package_cache.MAX_CACHE_JSON_BYTES

            def growing_read(fd: int, amount: int) -> bytes:
                # Simulate the file growing past the ceiling while the handle
                # is open, after fstat saw the small size: the kernel returns
                # more data than fstat accounted for.
                returned: bytes = b"x" * (limit + 1)
                return returned

            with mock.patch.object(package_cache.os, "read", side_effect=growing_read):
                with self.assertRaisesRegex(package_cache.BoundedJsonError, "grew past"):
                    package_cache.read_bounded_json(path)

    def test_deep_package_json_fails_closed_with_named_error(self) -> None:
        # 100k levels stays under the byte ceiling so the depth gate is the
        # one that fires.
        with tempfile.TemporaryDirectory() as tmp:
            package_dir = self._pkg(tmp, "deep", self._deep_text(100_000))
            valid, reason = package_cache.validate_package_cache(package_dir)
            self.assertFalse(valid)
            self.assertIn("nesting", reason)

    def test_read_bounded_json_depth_and_counts_have_named_errors(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "deep.json"
            path.write_text(self._deep_text(33), encoding="utf-8")
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "nesting exceeds 32"):
                package_cache.read_bounded_json(path)
            path.write_text(
                '{"a":' + '[' * 33 + ']' * 33 + '}', encoding="utf-8"
            )
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "nesting exceeds 32"):
                package_cache.read_bounded_json(path)

    def test_excessive_member_count_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "members.json"
            members = ",".join(f'"k{i}": 1' for i in range(package_cache.MAX_CACHE_JSON_MEMBERS + 1))
            path.write_text("{" + members + "}", encoding="utf-8")
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "object members"):
                package_cache.read_bounded_json(path)

    def test_excessive_node_count_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nodes.json"
            items = ",".join("1" for _ in range(package_cache.MAX_CACHE_JSON_NODES + 1))
            path.write_text("[" + items + "]", encoding="utf-8")
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "structural nodes"):
                package_cache.read_bounded_json(path)

    def test_build_report_reader_has_its_own_named_node_ceiling(self) -> None:
        # The report reads under its own ceilings, so the node limit that binds
        # it is 262144 rather than the shared 65536, and it stays named.
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "build-report.json"
            shared = ",".join("1" for _ in range(package_cache.MAX_CACHE_JSON_NODES + 1))
            path.write_text("[" + shared + "]", encoding="utf-8")
            # Under the shared node ceiling, so the report route accepts it.
            package_cache.read_build_report_json(path)
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "structural nodes"):
                package_cache.read_bounded_json(path)
            report = ",".join("1" for _ in range(package_cache.MAX_BUILD_REPORT_JSON_NODES + 1))
            path.write_text("[" + report + "]", encoding="utf-8")
            with self.assertRaisesRegex(
                package_cache.BoundedJsonError, "262144 structural nodes"
            ):
                package_cache.read_build_report_json(path)

    def test_duplicate_keys_are_rejected_with_named_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "dup.json"
            path.write_text('{"format": "a", "format": "b"}', encoding="utf-8")
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "duplicate JSON field: format"):
                package_cache.read_bounded_json(path)

    def test_malformed_utf8_is_a_named_controlled_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad_utf8.json"
            path.write_bytes(b'{"format": "\xff\xfe"}')
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "not valid UTF-8"):
                package_cache.read_bounded_json(path)

    def test_invalid_json_is_a_named_controlled_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "invalid.json"
            path.write_text("{not json", encoding="utf-8")
            with self.assertRaisesRegex(package_cache.BoundedJsonError, "not valid JSON"):
                package_cache.read_bounded_json(path)

    def test_wrong_top_level_type_fails_the_cache_contract(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            package_dir = self._pkg(tmp, "wrong_top", "[1, 2, 3]")
            (package_dir / "build-report.json").write_text("{}", encoding="utf-8")
            valid, reason = package_cache.validate_package_cache(package_dir)
            self.assertFalse(valid)
            self.assertIn("JSON objects", reason)

    def test_oversize_completion_manifest_fails_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            package_dir = Path(tmp) / "big_completion"
            package_dir.mkdir()
            (package_dir / "completion-manifest.json").write_text(
                '{"format": "x", "pad": "' + "A" * package_cache.MAX_CACHE_JSON_BYTES + '"}',
                encoding="utf-8",
            )
            valid, reason, _ = package_cache.validate_completion_manifest(package_dir)
            self.assertFalse(valid)
            self.assertIn("unreadable", reason)

    def test_deep_completion_manifest_fails_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            package_dir = Path(tmp) / "deep_completion"
            package_dir.mkdir()
            (package_dir / "completion-manifest.json").write_text(
                self._deep_text(100_000), encoding="utf-8"
            )
            valid, reason, _ = package_cache.validate_completion_manifest(package_dir)
            self.assertFalse(valid)
            self.assertIn("unreadable", reason)

    def test_duplicate_key_diagnosis_does_not_echo_attacker_bulk(self) -> None:
        """Rejection stays named, but a hostile key is not quoted back.

        Bounding the artifact does not bound the message it produces. A
        duplicate key under the byte ceiling is attacker-chosen text that would
        otherwise land verbatim in an exception and in whatever log captures
        it, so only a short prefix is echoed. The rejection itself is
        unchanged: still a named BoundedJsonError, not a silent last-wins.
        """
        bulk = "A" * 400_000
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "dup.json"
            # Two copies of the bulk key stay under MAX_CACHE_JSON_BYTES, so
            # this is a duplicate-key rejection, not a byte-ceiling rejection.
            text = '{"%s": 1, "%s": 2}' % (bulk, bulk)
            self.assertLess(len(text.encode("utf-8")), package_cache.MAX_CACHE_JSON_BYTES)
            path.write_text(text, encoding="utf-8")
            with self.assertRaises(package_cache.BoundedJsonError) as caught:
                package_cache.read_bounded_json(path)
            message = str(caught.exception)
            self.assertIn("duplicate JSON field", message)
            self.assertIn("...[truncated]", message)
            self.assertLess(len(message), 256)
            self.assertNotIn(bulk, message)

    def test_node_counter_never_undercounts_any_scalar_or_trailing_string(self) -> None:
        """The structural node count is a true lower bound, not a leaky one.

        Two ways the counter used to lose a node: a document whose final node
        was a string closer finished past the ceiling, because the in-string
        branch continues before the per-character test and there was no
        post-loop test; and the "was the previous character numeric" seed was
        the empty string, which is a substring of every string, so a document
        that *starts* with a digit had its leading number skipped entirely.
        """
        one_node = ["1", "-2", "1.5", "1e5", "-1.5e-3", "true", "false",
                    "null", '"s"', '""', "{}", "[]"]
        for text in one_node:
            with self.subTest(text=text):
                # Zero nodes is below any document, so it must be rejected.
                with self.assertRaises(package_cache.BoundedJsonError):
                    package_cache._bounded_json_scan(
                        text, max_depth=32, max_members=1 << 20,
                        max_items=1 << 20, max_nodes=0,
                    )
                # One node is exactly the document, so it must be accepted.
                package_cache._bounded_json_scan(
                    text, max_depth=32, max_members=1 << 20,
                    max_items=1 << 20, max_nodes=1,
                )
        # A document whose last node is a string closer: 2 nodes, not 1.
        with self.assertRaises(package_cache.BoundedJsonError):
            package_cache._bounded_json_scan(
                '["a"]', max_depth=32, max_members=1 << 20,
                max_items=1 << 20, max_nodes=1,
            )
        package_cache._bounded_json_scan(
            '["a"]', max_depth=32, max_members=1 << 20,
            max_items=1 << 20, max_nodes=2,
        )

    def test_read_loop_is_bounded_even_if_a_read_returns_more_than_requested(self) -> None:
        """The reader must terminate and fail closed, not loop.

        A real read never returns more than it was asked for, but the loop
        condition is written so that an over-long read short-circuits instead
        of driving the counter negative and re-entering os.read.
        """
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "short.json"
            path.write_text('{"a": 1}', encoding="utf-8")
            real_read = os.read

            def overlong_read(fd: int, n: int) -> bytes:
                returned: bytes = real_read(fd, n) + b"A" * (package_cache.MAX_CACHE_JSON_BYTES + 1)
                return returned

            with mock.patch.object(package_cache.os, "read", side_effect=overlong_read):
                with self.assertRaises(package_cache.BoundedJsonError) as caught:
                    package_cache.read_bounded_json(path)
            self.assertIn("grew past", str(caught.exception))

    def test_bounded_echo_truncates_strings_and_bounds_field_samples(self) -> None:
        """Untrusted text is quoted as a prefix, untrusted lists as a sample."""
        self.assertEqual(package_cache.bounded_echo("short"), "short")
        self.assertEqual(
            package_cache.bounded_echo("A" * 200),
            "A" * package_cache.MAX_JSON_ECHO_CHARS + "...[truncated]",
        )
        # Non-strings are rendered but still truncated, so a huge nested value
        # cannot be quoted whole either.
        self.assertEqual(package_cache.bounded_echo(7), "7")
        self.assertLess(len(package_cache.bounded_echo(["B" * 5000])), 256)
        many = package_cache.bounded_echo_fields({"f%03d" % i for i in range(500)})
        self.assertIn("(+492 more)", many)
        self.assertLess(len(many), 8 * (package_cache.MAX_JSON_ECHO_CHARS + 2) + 64)


class NanTrapCacheKeyTests(unittest.TestCase):
    """`make NAN_TRAP=1` changes both the generated C and the native flags inside the Makefile,
    so the cache key must name it: a trapped and an untrapped build never share an entry."""

    MANIFEST = {"executable": {"base": 0x08804000, "entry": 0x08804100}}
    PLAN = {
        "environment": {"GAME_BASE": "0x08804000", "GAME_ENTRY": "0x08804100", "TITLE_EXTRA_SPANS": ""},
        "codegen_profile": "none",
    }

    def test_only_make_s_enabling_value_turns_the_trap_on(self):
        for value, expected in (("1", True), (" 1 ", True), ("0", False), ("", False),
                                ("yes", False), ("11", False)):
            with self.subTest(value=value):
                self.assertIs(package_cache.nan_trap_enabled({"NAN_TRAP": value}), expected)
        self.assertFalse(package_cache.nan_trap_enabled({}))

    def test_native_flags_name_the_trap_and_leave_untrapped_flags_unchanged(self):
        untrapped = package_cache.native_compile_flags(environment={})
        self.assertNotIn("NAN_TRAP", untrapped)
        self.assertEqual(package_cache.native_compile_flags(environment={"NAN_TRAP": "0"}), untrapped)
        self.assertEqual(
            package_cache.native_compile_flags(environment={"NAN_TRAP": "1"}),
            untrapped + "|NAN_TRAP=1",
        )

    def test_both_option_builders_name_the_trap_identically(self):
        for environment in ({}, {"NAN_TRAP": "1"}):
            with self.subTest(environment=environment):
                cli = nk_cli._package_codegen_options(self.MANIFEST, environment)
                with mock.patch.dict(os.environ, environment, clear=True):
                    planner = title_codegen_plan._cache_codegen_options(
                        self.PLAN, selected_optional=set(), funcs_per_chunk=2000
                    )
                self.assertEqual(cli.get("nan_trap"), planner.get("nan_trap"))
                if environment:
                    self.assertIs(cli["nan_trap"], True)
                else:
                    self.assertNotIn("nan_trap", cli)
                    self.assertNotIn("nan_trap", planner)

    def test_both_option_builders_write_several_spans_alike(self):
        # Failing before: the CLI joined the spans with commas and the planner with colons, so a
        # finished build of a title with two spans never matched the key the launcher looks for.
        spans = [{"start": 0x08810000, "end": 0x08810100}, {"start": 0x08820000, "end": 0x08820040}]
        for count, expected in ((0, ""), (1, "0x08810000,0x08810100"),
                                (2, "0x08810000,0x08810100:0x08820000,0x08820040")):
            with self.subTest(spans=count):
                executable = {**self.MANIFEST["executable"], "extra_executable_spans": spans[:count]}
                cli = nk_cli._package_codegen_options({"executable": executable}, {})
                rendered = title_codegen_plan._span_environment({"executable": executable})
                self.assertEqual(rendered["TITLE_EXTRA_SPANS"], expected)
                self.assertEqual(cli["title_extra_spans"], expected)

    def test_ace_mode_never_changes_codegen_or_the_package_key(self):
        # Ace Mode (src/rt/ace.h) is a runtime launch line only: no codegen option, native
        # flag or package cache key may read it (invariant A6).
        ace = {
            "SR_ACE": "v1;af=16;text=on;readout=on;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off",
            "SR_ACE_REPORT": "ace-report.json",
        }
        def planner(environment):
            with mock.patch.dict(os.environ, environment, clear=True):
                return title_codegen_plan._cache_codegen_options(
                    self.PLAN, selected_optional=set(), funcs_per_chunk=2000
                )

        builders = {
            "cli": lambda environment: nk_cli._package_codegen_options(self.MANIFEST, environment),
            "planner": planner,
            "native": lambda environment: package_cache.native_compile_flags(environment=environment),
        }
        for name, options in builders.items():
            with self.subTest(builder=name):
                self.assertEqual(options({}), options(ace))

    def test_a_trapped_key_never_matches_an_untrapped_package(self):
        def key(environment):
            return package_cache.build_cache_key(
                input_hashes={
                    "executable": {"sha256": "1" * 64},
                    "manifest": {"sha256": "2" * 64},
                    "modules": [],
                    "psp_header": None,
                },
                codegen_options=nk_cli._package_codegen_options(self.MANIFEST, environment),
                analyzer_sha256="3" * 64,
                codegen_sha256="4" * 64,
                compiler="gcc:test",
                target="x86_64-test",
                runtime_source_digest="5" * 64,
                compile_flags=package_cache.native_compile_flags(environment=environment),
            )

        untrapped, trapped = key({}), key({"NAN_TRAP": "1"})
        self.assertNotEqual(untrapped["aot"]["digest"], trapped["aot"]["digest"])
        self.assertNotEqual(untrapped["native"]["digest"], trapped["native"]["digest"])
        decision = package_cache.compare_cache_keys(trapped, untrapped)
        self.assertEqual(decision.action, "aot-regenerate")


class ObjectCacheTests(unittest.TestCase):
    """#1306: compiled objects shared between package builds in the player data folder."""

    COMMAND = "gcc -O0 -Isrc/rt -MMD -MP -MF /b/x/hle.d -MT /b/x/hle.o -c src/rt/hle.c -o /b/x/hle.o"

    def test_compile_commands_are_read_exactly_or_not_at_all(self) -> None:
        command = package_cache.parse_compile_command(self.COMMAND)
        self.assertIsNotNone(command)
        self.assertEqual((command.source, command.output), ("src/rt/hle.c", "/b/x/hle.o"))
        for line in (
            "gcc -o player.exe a.o b.o",  # a link
            "gcc -c a.c b.c -o x.o",  # two sources
            "gcc -c a.S -o a.o",  # not C
            "gcc -c a.c",  # no named object
            "gcc -c 'a.c -o a.o",  # does not split
            "echo -c a.c -o a.o x",  # one source, but a positional too many
        ):
            self.assertIsNone(package_cache.parse_compile_command(line), line)

    def test_preprocess_keeps_the_dependency_file_and_drops_the_object(self) -> None:
        command = package_cache.parse_compile_command(self.COMMAND)
        argv = package_cache.preprocess_command(command)
        self.assertEqual(argv[-2:], ["-E", "-P"])
        self.assertNotIn("-c", argv)
        self.assertNotIn("-o", argv)
        self.assertEqual(argv[argv.index("-MF") + 1], "/b/x/hle.d")
        without_depfile = package_cache.parse_compile_command("gcc -MMD -c a.c -o a.o")
        self.assertEqual(package_cache.preprocess_command(without_depfile), ["gcc", "a.c", "-E", "-P"])

    def test_key_names_compiler_command_and_input_but_not_the_build_folder(self) -> None:
        def key(line: str, *, build_dir: str, preprocessed: bytes = b"int x;\n",
                compiler: str = "gcc:1") -> str:
            return str(package_cache.object_cache_key(
                package_cache.parse_compile_command(line),
                compiler_identity_text=compiler,
                build_dir=build_dir,
                preprocessed=preprocessed,
            ))

        base = key("gcc -O0 -I/one/b -c a.c -o /one/b/a.o", build_dir="/one/b")
        self.assertEqual(base, key("gcc -O0 -I/two/b -c a.c -o /two/b/a.o", build_dir="/two/b"))
        self.assertNotEqual(base, key("gcc -O2 -I/one/b -c a.c -o /one/b/a.o", build_dir="/one/b"))
        self.assertNotEqual(base, key("gcc -O0 -I/one/b -c a.c -o /one/b/a.o", build_dir="/one/b",
                                      preprocessed=b"int y;\n"))
        self.assertNotEqual(base, key("gcc -O0 -I/one/b -c a.c -o /one/b/a.o", build_dir="/one/b",
                                      compiler="gcc:2"))
        self.assertRegex(base, r"^[0-9a-f]{64}$")

    def test_a_folder_name_that_is_not_utf8_has_a_key(self) -> None:
        # Python hands such a name over with its bytes escaped ("surrogateescape").
        def key(folder: bytes) -> str:
            name = folder.decode("utf-8", errors="surrogateescape")
            command = package_cache.parse_compile_command(f"gcc -I/{name}/inc -c a.c -o /b/a.o")
            assert command is not None
            return str(package_cache.object_cache_key(
                command, compiler_identity_text="gcc:1", build_dir="/b", preprocessed=b"int x;\n"))

        self.assertEqual(key(b"jos\xe9"), key(b"jos\xe9"))
        self.assertNotEqual(key(b"jos\xe9"), key(b"jos\xe8"))

    def test_store_fetch_prune_and_clear_touch_only_cached_objects(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch) / "objects"
            cache = package_cache.ObjectCache(root)
            source = Path(scratch) / "a.o"
            keys = [format(index, "064x") for index in (1, 2, 3)]
            for index, key in enumerate(keys):
                source.write_bytes(bytes([index + 1]) * 100)
                self.assertTrue(cache.store(key, source))
                os.utime(cache.path_for(key), ns=(index * 10**9, index * 10**9))
            source.write_bytes(b"")
            self.assertFalse(cache.store(format(9, "064x"), source), "an empty object is never stored")
            with self.assertRaises(package_cache.PackageCacheError):
                cache.path_for("../escape")

            destination = Path(scratch) / "build" / "b.o"
            self.assertTrue(cache.fetch(keys[0], destination))
            self.assertEqual(destination.read_bytes(), b"\x01" * 100)
            self.assertFalse(cache.fetch(format(8, "064x"), destination))

            stored_size = cache.path_for(keys[0]).stat().st_size
            unrelated = root / keys[1][:2] / "notes.txt"
            unrelated.write_text("kept", encoding="utf-8")
            # keys[0] was just used, so the oldest unused object goes first.
            self.assertEqual(cache.prune(2 * stored_size), 1)
            self.assertFalse(cache.path_for(keys[1]).exists())
            self.assertTrue(cache.path_for(keys[0]).exists())
            self.assertEqual(cache.size(), 2 * stored_size)
            self.assertEqual(cache.clear(), 2)
            self.assertEqual(cache.entries(), [])
            self.assertEqual(unrelated.read_text(encoding="utf-8"), "kept")

    def test_a_damaged_object_is_removed_and_never_handed_out(self) -> None:
        """#5702: a file with the right name and wrong bytes, such as a power cut leaves."""
        with tempfile.TemporaryDirectory() as scratch:
            cache = package_cache.ObjectCache(Path(scratch) / "objects")
            source = Path(scratch) / "a.o"
            source.write_bytes(b"object bytes" * 100)
            key = format(1, "064x")
            cached = cache.path_for(key)
            destination = Path(scratch) / "build" / "a.o"
            self.assertTrue(cache.store(key, source))
            whole = cached.read_bytes()
            header = whole[:-len(source.read_bytes())]
            for name, damage in {
                "zeros": bytes(len(whole)),
                "zeros after the digest": header + bytes(len(whole) - len(header)),
                "cut": whole[:-1],
                "cut in the digest": whole[:20],
                "only the digest": header,
                "a digest of nothing": header.replace(
                    package_cache.sha256_bytes(source.read_bytes()).encode("ascii"),
                    package_cache.sha256_bytes(b"").encode("ascii")),
                "empty": b"",
                "no digest": source.read_bytes(),
                "one bit": whole[:-1] + bytes([whole[-1] ^ 1]),
            }.items():
                with self.subTest(name):
                    cached.write_bytes(damage)
                    before = cache.damaged
                    self.assertFalse(cache.fetch(key, destination))
                    self.assertEqual(cache.damaged, before + 1)
                    self.assertFalse(destination.exists())
                    self.assertFalse(cached.exists())
                    self.assertFalse(cache.fetch(key, destination))
                    self.assertEqual(cache.damaged, before + 1, "a missing object is not damaged")
                    self.assertTrue(cache.store(key, source))
                    self.assertTrue(cache.fetch(key, destination))
                    self.assertEqual(destination.read_bytes(), source.read_bytes())
                    destination.unlink()

            # Another build has the damaged file open, which Windows does not let go of: it is a
            # miss all the same, and the new object takes its place.
            cached.write_bytes(b"")
            with mock.patch.object(Path, "unlink", side_effect=PermissionError(13, "in use")):
                self.assertFalse(cache.fetch(key, destination))
            self.assertTrue(cache.store(key, source))
            self.assertTrue(cache.fetch(key, destination))

    def test_a_file_system_error_in_a_fetch_never_ends_the_build(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            cache = package_cache.ObjectCache(Path(scratch) / "objects")
            source = Path(scratch) / "a.o"
            source.write_bytes(b"object bytes")
            key = format(1, "064x")
            destination = Path(scratch) / "build" / "a.o"
            self.assertTrue(cache.store(key, source))
            for error in (PermissionError(13, "Permission denied"), OSError(5, "I/O error")):
                with self.subTest("read", error=error), \
                        mock.patch.object(Path, "read_bytes", side_effect=error):
                    self.assertFalse(cache.fetch(key, destination))
                self.assertFalse(destination.exists())
                self.assertEqual(cache.damaged, 0, "an unreadable object is not known to be damaged")
                self.assertTrue(cache.path_for(key).is_file())

            # The object is in place although its last use could not be recorded.
            with mock.patch.object(package_cache.os, "utime",
                                   side_effect=PermissionError(13, "Permission denied")) as utime:
                self.assertTrue(cache.fetch(key, destination))
            utime.assert_called_once()
            self.assertEqual(destination.read_bytes(), source.read_bytes())

    def test_a_folder_that_cannot_be_listed_counts_as_empty(self) -> None:
        """The cache's own folder, or one inside it: cleanup and size go on with the others."""
        listed = Path.iterdir
        with tempfile.TemporaryDirectory() as scratch:
            cache = package_cache.ObjectCache(Path(scratch) / "objects")
            source = Path(scratch) / "a.o"
            source.write_bytes(b"object bytes")
            closed, readable = (cache.path_for(digit * 64) for digit in "12")
            for digit in "12":
                self.assertTrue(cache.store(digit * 64, source))
            size = readable.stat().st_size

            def refuse(folder: Path) -> Any:
                def iterdir(path: Path) -> Any:
                    if path == folder:
                        raise PermissionError(13, "Permission denied")
                    return listed(path)
                return mock.patch.object(Path, "iterdir", iterdir)

            with refuse(cache.root):
                self.assertEqual((cache.entries(), cache.size(), cache.prune(0), cache.clear()), ([], 0, 0, 0))
            with refuse(closed.parent):
                self.assertEqual((cache.entries(), cache.size()), ([readable], size))
                self.assertEqual(cache.prune(0), 1)
            self.assertEqual(cache.entries(), [closed])

    def test_an_object_is_on_the_disk_before_it_has_its_name(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            cache = package_cache.ObjectCache(Path(scratch) / "objects")
            source = Path(scratch) / "a.o"
            source.write_bytes(b"object bytes")
            key = format(1, "064x")
            steps = []
            fsync, replace = os.fsync, os.replace

            def flushed(descriptor: int) -> None:
                steps.append(("flush", os.fstat(descriptor).st_size))
                fsync(descriptor)

            def renamed(old: Any, new: Any) -> None:
                steps.append(("rename", Path(old).stat().st_size))
                replace(old, new)

            with mock.patch.object(package_cache.os, "fsync", flushed), \
                    mock.patch.object(package_cache.os, "replace", renamed):
                self.assertTrue(cache.store(key, source))
            size = cache.path_for(key).stat().st_size
            self.assertEqual(steps, [("flush", size), ("rename", size)])

            # A write that fails leaves no part of an object behind, and the build goes on.
            other = format(2, "064x")
            with mock.patch.object(package_cache.os, "fsync", side_effect=OSError(28, "disk full")):
                self.assertFalse(cache.store(other, source))
            self.assertEqual([path.name for path in cache.root.rglob("*") if path.is_file()],
                             [cache.path_for(key).name])

    def test_objects_of_older_versions_are_not_used_and_are_removed(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            cache = package_cache.ObjectCache(Path(scratch) / "objects")
            source = Path(scratch) / "a.o"
            source.write_bytes(b"object bytes")
            old_key, key = format(1, "064x"), format(2, "064x")
            old = cache.path_for(old_key).with_suffix(".o")
            old.parent.mkdir(parents=True)
            old.write_bytes(b"an object without a digest")
            unrelated = old.with_name("notes.o")
            unrelated.write_bytes(b"kept")
            self.assertTrue(cache.store(key, source))

            self.assertFalse(cache.fetch(old_key, Path(scratch) / "b.o"))
            self.assertEqual(cache.entries(), [cache.path_for(key)])
            self.assertEqual(cache.size(), old.stat().st_size + cache.path_for(key).stat().st_size)
            self.assertEqual(cache.prune(10**9), 1)
            self.assertFalse(old.exists())
            self.assertTrue(cache.path_for(key).exists())
            old.write_bytes(b"an object without a digest")
            self.assertEqual(cache.clear(), 2)
            self.assertEqual(unrelated.read_bytes(), b"kept")

    def test_limit_and_root(self) -> None:
        self.assertEqual(package_cache.object_cache_limit({}), package_cache.DEFAULT_OBJECT_CACHE_MAX_BYTES)
        self.assertEqual(package_cache.object_cache_limit({"NK_OBJECT_CACHE_MAX_BYTES": "5"}), 5)
        for bad in ("-1", "lots"):
            with self.assertRaises(package_cache.PackageCacheError):
                package_cache.object_cache_limit({"NK_OBJECT_CACHE_MAX_BYTES": bad})
        with tempfile.TemporaryDirectory() as scratch:
            self.assertEqual(
                package_cache.object_cache_root(scratch),
                Path(scratch).resolve().joinpath("cache", "objects"),
            )
        self.assertEqual(nk_cli._OBJECT_CACHE_DIR_ENV, package_cache.OBJECT_CACHE_DIR_ENV)
        self.assertEqual(nk_cli._OBJECT_CACHE_ROOT_PARTS, package_cache.OBJECT_CACHE_ROOT_PARTS)
        self.assertEqual(nk_cli._SHARED_LIBRARY_CACHE_DIR_ENV,
                         package_cache.SHARED_LIBRARY_CACHE_DIR_ENV)
        self.assertEqual(nk_cli._SHARED_LIBRARY_CACHE_ROOT_PARTS,
                         package_cache.SHARED_LIBRARY_CACHE_ROOT_PARTS)
        self.assertNotEqual(package_cache.SHARED_LIBRARY_CACHE_ROOT_PARTS,
                            package_cache.OBJECT_CACHE_ROOT_PARTS)
        # The player clears the same folder (src/player/package_builder.c).
        player = (ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        self.assertIn('"%s%ccache%cshared-libraries"', player)
        # Settings off reaches the planner as no library cache at all.
        source = Path(nk_cli.__file__).read_text(encoding="utf-8")
        self.assertIn('if getattr(args, "no_shared_libraries", False):', source)
        builder = (ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        self.assertIn('if (session->no_shared_libraries) argv[argc++] = "--no-shared-libraries";',
                      builder)


class SharedBuildRootTests(unittest.TestCase):
    """The folder every package build shares the project fonts in (#5697)."""

    def test_the_name_follows_what_the_fonts_are_made_from(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            program, user = Path(scratch) / "program", Path(scratch) / "user"
            for name in package_cache.SHARED_BUILD_INPUT_FILES:
                (program / name).parent.mkdir(parents=True, exist_ok=True)
                (program / name).write_bytes(b"first")
            face = program / "assets" / "fonts" / "face.ttf"
            face.parent.mkdir(parents=True)
            face.write_bytes(b"first")
            first = package_cache.shared_build_root(user, program)
            self.assertEqual(first.parent, user.resolve().joinpath("cache", "build-shared"))
            self.assertFalse(user.exists(), "naming the folder writes nothing")
            # Another release: other bytes with an older file time, which Make can't see.
            for path in (face, program / "tools" / "ttf2pgf.py"):
                path.write_bytes(b"other")
                os.utime(path, (1, 1))
                other = package_cache.shared_build_root(user, program)
                self.assertNotEqual(other, first)
                path.write_bytes(b"first")
                self.assertEqual(package_cache.shared_build_root(user, program), first)

    def test_every_prerequisite_of_a_shared_font_names_the_folder(self) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("NOT_RUN: needs GNU Make to read the font rules")
        with tempfile.TemporaryDirectory(prefix="nk-font-rules-") as scratch:
            # The rules alone: a stub Makefile, so that nothing is looked up or built.
            stub = Path(scratch) / "stub.mk"
            stub.write_text("MAKECMDGOALS := clean-preview\ninclude mk/housekeeping.mk\n", encoding="utf-8")
            listed = subprocess.run([make, "-pnq", "-f", str(stub), "project-fonts",
                                     f"BUILD_ROOT={Path(scratch).as_posix()}"], cwd=ROOT,
                                    capture_output=True, text=True, errors="replace").stdout
        fonts = re.findall(r"(?m)^.*/project-font/\S+\.pgf: (.+)$", listed)
        self.assertEqual(len(fonts), 18, listed[-2000:])
        prerequisites = {name for font in fonts for name in font.split()}
        # A missing manifest or licence forces a rebuild; FORCE is a phony target,
        # not a source file in the shared build key.
        self.assertIn("FORCE", prerequisites)
        prerequisites.remove("FORCE")
        for prerequisite in prerequisites:
            self.assertTrue(
                prerequisite in package_cache.SHARED_BUILD_INPUT_FILES
                or any(prerequisite.startswith(f"{directory}/")
                       for directory in package_cache.SHARED_BUILD_INPUT_DIRECTORIES),
                f"shared_build_root does not cover {prerequisite}")

    def test_the_folder_is_no_part_of_the_package_key(self) -> None:
        manifest_path = ROOT / "assets" / "titles" / "synthetic.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        identity = package_cache.build_title_input_identity(
            manifest=manifest, executable_name="synthetic.elf", executable_sha256="a" * 64, modules=[])
        keys = []
        with mock.patch.object(package_cache, "compiler_identity", return_value="gcc:fixture"), \
                mock.patch.object(package_cache, "compiler_target", return_value="fixture"):
            for root in ({}, {"BUILD_ROOT": "/one"}, {"BUILD_ROOT": "/two"}):
                environment = {k: v for k, v in os.environ.items() if k != "BUILD_ROOT"} | root
                with mock.patch.dict(os.environ, environment, clear=True):
                    keys.append(nk_cli._current_package_cache_key(
                        manifest, manifest_path, "a" * 64, None, None, identity, target="host"))
        self.assertEqual(keys[0], keys[1])
        self.assertEqual(keys[1], keys[2])


class HelperToolTests(unittest.TestCase):
    """nk_decrypt and nk_disc_expand, built for the Python tools (#5697)."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.program = Path(scratch.name).resolve() / "program"
        self.user = Path(scratch.name).resolve() / "user"
        self.tools = self.user / "cache" / "build-shared" / "tools"
        self.builds = 0

    def find(self, key: str = "a" * 64, user: Path | None = None, content: bytes = b"tool") -> Path:
        def build(work: Path, out: Path) -> None:
            self.builds += 1
            (work / "part.o").write_bytes(b"object")
            out.write_bytes(content[:1])
            # Half written: nobody may find it under a tool's name.
            self.assertEqual(self.finished(), self.before)
            out.write_bytes(content)

        self.before = self.finished()
        tool: Path = package_cache.find_or_build_helper_tool("nk_tool", key, self.program, user, build)
        return tool

    def finished(self) -> list[Path]:
        return sorted(path for path in self.tools.glob("nk_tool-*/*") if path.name != ".complete")

    def test_a_tool_is_built_once_in_the_data_folder_and_appears_whole(self) -> None:
        tool = self.find(user=self.user)
        self.assertEqual(tool.parent.parent, self.tools)
        self.assertEqual(tool.read_bytes(), b"tool")
        self.assertEqual(self.find(user=self.user), tool)
        self.assertEqual(self.builds, 1)
        self.assertCountEqual(self.tools.glob("*/*"), [tool, tool.parent / ".complete"])
        self.assertFalse(self.program.exists())
        # Other sources make another tool; the first may still be running.
        other = self.find("b" * 64, self.user)
        self.assertNotEqual(other, tool)
        self.assertEqual(self.finished(), sorted([tool, other]))

    def test_damaged_tools_are_rebuilt_once(self) -> None:
        tool = self.find(user=self.user)
        for damage in (b"", b"to", b"bad!"):
            with self.subTest(damage=damage):
                tool.write_bytes(damage)
                builds = self.builds
                with contextlib.redirect_stderr(io.StringIO()) as log:
                    self.assertEqual(self.find(user=self.user).read_bytes(), b"tool")
                self.assertIn("Rebuilding nk_tool", log.getvalue())
                self.assertEqual(self.find(user=self.user), tool)
                self.assertEqual(self.builds, builds + 1)

    def test_a_missing_record_or_wrong_size_cannot_bless_a_tool(self) -> None:
        tool = self.find(user=self.user)
        record = tool.parent / ".complete"
        digest = package_cache.sha256_file(tool)
        self.assertEqual(record.read_bytes(), f"4 {digest}".encode("ascii"))
        record.unlink()
        self.assertEqual(self.find(user=self.user), tool)
        record.write_bytes(f"5 {digest}".encode("ascii"))
        self.assertEqual(self.find(user=self.user), tool)
        self.assertEqual(self.builds, 3)

    def test_bad_program_copy_is_left_alone(self) -> None:
        packaged = self.find()
        packaged.write_bytes(b"")
        tool = self.find(user=self.user)
        self.assertEqual(tool.parent.parent, self.tools)
        self.assertEqual(tool.read_bytes(), b"tool")
        self.assertEqual(packaged.read_bytes(), b"")
        self.assertEqual(self.find(user=self.user), tool)
        self.assertEqual(self.builds, 2)

    def test_directory_in_place_of_tool_is_not_replaced(self) -> None:
        tool = self.find(user=self.user)
        tool.unlink()
        tool.mkdir()
        with self.assertRaises(IsADirectoryError):
            self.find(user=self.user)
        self.assertTrue(tool.is_dir())
        self.assertEqual(self.builds, 1)

    def test_start_failure_rebuilds_once_but_an_exit_status_does_not(self) -> None:
        launch = mock.Mock()
        for module in (decrypt_tool, disc_expand_tool):
            with self.subTest(module=module.__name__), \
                    mock.patch.object(module, "_compiler", return_value="synthetic-cc"), \
                    mock.patch.object(subprocess, "run") as run:
                def compile_or_run(command, **options):
                    if command[0] == "synthetic-cc":
                        if "-c" not in command:
                            self.builds += 1
                        return _slow_compiler(command)
                    return launch(command)

                run.side_effect = compile_or_run
                self.builds = 0
                tool = module.find_or_build_tool(ROOT, self.user)
                refused = subprocess.CompletedProcess([], 1, "", "refused")
                launch.side_effect = [refused]
                self.assertIs(package_cache.run_helper_tool(tool, [], mock.Mock()), refused)
                launch.reset_mock()
                launch.side_effect = [PermissionError("blocked"), refused]
                with contextlib.redirect_stderr(io.StringIO()) as log:
                    if module is disc_expand_tool:
                        with self.assertRaisesRegex(RuntimeError, "exit 1.*refused"):
                            module.run_tool("probe", data_root=self.user)
                    else:
                        self.assertEqual(decrypt_tool._run_tool_member(
                            tool, self.program, "member", self.user, self.user), (1, "refused"))
                self.assertIn("Rebuilding nk_", log.getvalue())
                self.assertEqual((self.builds, launch.call_count), (2, 2))
                launch.reset_mock()
                launch.side_effect = OSError("still blocked")
                with self.assertRaisesRegex(OSError, "still blocked"):
                    if module is disc_expand_tool:
                        module.run_tool("probe", data_root=self.user)
                    else:
                        decrypt_tool._run_tool_member(tool, self.program, "member", self.user, self.user)
                self.assertEqual((self.builds, launch.call_count), (3, 2))

    def test_a_tool_the_program_already_has_is_used(self) -> None:
        tool = self.find()
        self.assertEqual(tool.parent.parent, self.program / "build")
        self.assertEqual(self.find(user=self.user), tool)
        self.assertEqual(self.builds, 1)
        self.assertFalse(self.user.exists())

    def test_a_failed_build_leaves_nothing(self) -> None:
        def build(work: Path, out: Path) -> None:
            out.write_bytes(b"half")
            raise RuntimeError("compiler failed")

        with self.assertRaisesRegex(RuntimeError, "compiler failed"):
            package_cache.find_or_build_helper_tool("nk_tool", "a" * 64, self.program, self.user, build)
        self.assertEqual(list(self.tools.glob("*/*")), [])

    def test_a_refused_rename_takes_the_other_commands_tool_or_tries_again(self) -> None:
        """Windows refuses to rename onto a finished tool, and to rename a file a scanner holds."""
        rename = os.rename

        def another_was_first(source, target):
            target.mkdir()
            winner = target / next(p.name for p in source.iterdir() if p.name != ".complete")
            winner.write_bytes(b"theirs")
            (target / ".complete").write_text("6 " + package_cache.sha256_file(winner), encoding="ascii")
            if damaged:
                winner.write_bytes(b"broken")
            raise refusal

        for key, refusal, damaged in (("a", PermissionError, False), ("d", FileExistsError, False),
                                     ("e", PermissionError, True), ("f", FileExistsError, True)):
            with self.subTest(refusal=refusal, damaged=damaged), \
                    mock.patch.object(package_cache.os, "rename", side_effect=another_was_first):
                self.assertEqual(self.find(key * 64, self.user).read_bytes(),
                                 b"tool" if damaged else b"theirs")
        with mock.patch.object(package_cache.time, "sleep"):
            with mock.patch.object(package_cache.os, "rename",
                                   side_effect=[PermissionError, mock.DEFAULT], wraps=rename):
                self.assertEqual(self.find("b" * 64, self.user).read_bytes(), b"tool")
            with mock.patch.object(package_cache.os, "rename", side_effect=PermissionError):
                with self.assertRaises(PermissionError):
                    self.find("c" * 64, self.user)
        self.assertEqual(len(list(self.tools.glob("*/*"))), 10)


class PackageOptimizationTests(unittest.TestCase):
    """A package build compiles the runtime at -O2 and generated code at one measured level
    for every title unless the caller sets one (#1296, #1730); the key names what Make used."""

    def test_every_title_gets_the_measured_level(self):
        self.assertEqual(package_cache.PACKAGE_RECOMP_OPT, "-O1")
        self.assertEqual(
            package_cache.package_optimization({}),
            {"RUNTIME_OPT": "-O2", "RECOMP_OPT": package_cache.PACKAGE_RECOMP_OPT},
        )

    def test_a_caller_set_value_wins(self):
        self.assertEqual(
            package_cache.package_optimization({"RUNTIME_OPT": "-O0", "RECOMP_OPT": "-O0"}),
            {"RUNTIME_OPT": "-O0", "RECOMP_OPT": "-O0"},
        )
        self.assertEqual(
            package_cache.package_optimization({"RECOMP_OPT": "-O1"})["RECOMP_OPT"], "-O1"
        )

    def test_planner_and_player_keys_name_the_package_optimization(self):
        recomp = package_cache.PACKAGE_RECOMP_OPT
        for profile in ("none", "hst"):
            with self.subTest(profile=profile):
                captured = []
                manifest = {
                    "executable": {"base": 0x08804000, "entry": 0x08804100},
                    "codegen_profile": profile,
                }
                plan = {
                    "environment": {
                        "GAME_BASE": "0x08804000", "GAME_ENTRY": "0x08804100",
                        "TITLE_EXTRA_SPANS": "",
                    },
                    "codegen_profile": profile,
                }
                with mock.patch.object(
                    package_cache, "build_cache_key",
                    side_effect=lambda sink=captured, **kwargs: sink.append(kwargs) or {},
                ), mock.patch.object(
                    package_cache, "compiler_identity", return_value="synthetic-compiler"
                ), mock.patch.object(
                    package_cache, "compiler_target", return_value="synthetic-target"
                ), mock.patch.object(
                    nk_cli, "_runtime_build_environment", return_value={}
                ), mock.patch.dict(os.environ, {}, clear=True),                         tempfile.TemporaryDirectory(prefix="package_opt_") as temp_dir:
                    manifest_path = Path(temp_dir) / "synthetic.json"
                    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                    nk_cli._current_package_cache_key(
                        manifest, manifest_path, "1" * 64, None, None, {}, public_safe=True,
                    )
                    title_codegen_plan._cache_key_for_build(
                        input_hashes={}, title_input_identity={}, plan=plan,
                        selected_optional=set(), funcs_per_chunk=2000, public_safe=True,
                        compiler_name="gcc",
                    )
                cli_flags, planner_flags = (call["compile_flags"] for call in captured)
                self.assertEqual(cli_flags, planner_flags)
                self.assertTrue(cli_flags.startswith("|-O2|"), cli_flags)
                self.assertIn(f"|{recomp}|", cli_flags)

    def test_unset_recomp_flags_are_keyed_at_the_level_make_derives_them_from(self):
        # Make: RECOMP_FLAGS ?= $(RECOMP_OPT) ... Unset flags at -O1 compile at -O1, so they must
        # not share a key with an explicit -O0 flag string under the same RECOMP_OPT.
        unset = package_cache.native_compile_flags(environment={"RECOMP_OPT": "-O1"})
        explicit_o0 = package_cache.native_compile_flags(environment={
            "RECOMP_OPT": "-O1",
            "RECOMP_FLAGS": "-O0 -w -fno-strict-aliasing -fno-var-tracking -ftrack-macro-expansion=0",
        })
        explicit_o1 = package_cache.native_compile_flags(environment={
            "RECOMP_OPT": "-O1",
            "RECOMP_FLAGS": "-O1 -w -fno-strict-aliasing -fno-var-tracking -ftrack-macro-expansion=0",
        })
        self.assertNotEqual(unset, explicit_o0)
        self.assertEqual(unset, explicit_o1)

    def test_default_recomp_flags_are_the_makefile_s(self):
        makefile = read_makefile(Path(__file__).resolve().parents[1])
        line = re.search(r"^RECOMP_FLAGS \?= (.+)$", makefile, re.MULTILINE)
        self.assertIsNotNone(line)
        expanded = (line.group(1).replace("$(RECOMP_OPT)", "-O1")
                    .replace("$(RECOMP_GCC_ONLY_FLAGS)", "-ftrack-macro-expansion=0")
                    .replace("$(NAN_TRAP_CFLAG)", ""))
        self.assertEqual(expanded.split(), package_cache.default_recomp_flags("-O1").split())

    def test_the_reported_level_is_the_one_make_compiles_with(self):
        for environment, level in (
            ({"RECOMP_OPT": "-O1"}, "-O1"),
            ({}, "-O0"),
            ({"RECOMP_OPT": "-O1", "RECOMP_FLAGS": "-O0 -w"}, "-O0"),
            ({"RECOMP_OPT": "-O0", "RECOMP_FLAGS": "-O2 -w -O1"}, "-O1"),
            ({"RECOMP_OPT": "-O2", "RECOMP_FLAGS": "-w"}, "-O0"),
            ({"RECOMP_FLAGS": "-O -w"}, "-O1"),
        ):
            with self.subTest(environment=environment):
                self.assertEqual(package_cache.effective_recomp_opt(environment), level)

    def test_the_optimized_cosimulation_lane_runs_the_package_level(self):
        # cosim-selftest-opt proves AOT/interpreter parity for code built the way packages are.
        makefile = read_makefile(Path(__file__).resolve().parents[1])
        lane = re.search(r"^COSIM_OPT_LEVEL \?= (\S+)$", makefile, re.MULTILINE)
        self.assertIsNotNone(lane)
        self.assertEqual(lane.group(1), package_cache.PACKAGE_RECOMP_OPT)


class PackageChunkingTests(unittest.TestCase):
    """A package build chunks generated C by size unless the caller sets a target (#1296),
    and both package routes name that target in the cache key."""

    def test_default_and_a_caller_set_value(self):
        self.assertEqual(package_cache.package_chunking({}), {"CHUNK_TARGET_BYTES": "4000000"})
        self.assertEqual(package_cache.package_chunking({"CHUNK_TARGET_BYTES": ""}),
                         {"CHUNK_TARGET_BYTES": "4000000"})
        self.assertEqual(package_cache.package_chunking({"CHUNK_TARGET_BYTES": "123456"}),
                         {"CHUNK_TARGET_BYTES": "123456"})

    def test_planner_and_player_keys_name_the_package_chunking(self):
        manifest = {
            "executable": {"base": 0x08804000, "entry": 0x08804100},
            "codegen_profile": "hst",
        }
        plan = {
            "environment": {
                "GAME_BASE": "0x08804000", "GAME_ENTRY": "0x08804100", "TITLE_EXTRA_SPANS": "",
            },
            "codegen_profile": "hst",
        }
        for environment, expected in (({}, "4000000"), ({"CHUNK_TARGET_BYTES": "123456"}, "123456")):
            with self.subTest(environment=environment):
                captured = []
                with mock.patch.object(
                    package_cache, "build_cache_key",
                    side_effect=lambda sink=captured, **kwargs: sink.append(kwargs) or {},
                ), mock.patch.object(
                    package_cache, "compiler_identity", return_value="synthetic-compiler"
                ), mock.patch.object(
                    package_cache, "compiler_target", return_value="synthetic-target"
                ), mock.patch.dict(os.environ, environment, clear=True), mock.patch.object(
                    nk_cli, "_runtime_build_environment", side_effect=lambda **_: dict(os.environ)
                ), tempfile.TemporaryDirectory(prefix="package_chunks_") as temp_dir:
                    manifest_path = Path(temp_dir) / "synthetic.json"
                    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
                    nk_cli._current_package_cache_key(
                        manifest, manifest_path, "1" * 64, None, None, {}, public_safe=True,
                    )
                    title_codegen_plan._cache_key_for_build(
                        input_hashes={}, title_input_identity={}, plan=plan,
                        selected_optional=set(), funcs_per_chunk=2000, public_safe=True,
                        compiler_name="gcc",
                    )
                cli_options, planner_options = (call["codegen_options"] for call in captured)
                self.assertEqual(cli_options["chunk_target_bytes"], expected)
                self.assertEqual(planner_options["chunk_target_bytes"], expected)

    def test_both_option_builders_name_the_chunk_target_identically(self):
        """Any caller of either builder gets the target codegen uses, not only the key routes."""
        manifest = {"executable": {"base": 0x08804000, "entry": 0x08804100}, "codegen_profile": "hst"}
        plan = {
            "environment": {
                "GAME_BASE": "0x08804000", "GAME_ENTRY": "0x08804100", "TITLE_EXTRA_SPANS": "",
            },
            "codegen_profile": "hst",
        }
        for environment, expected in (({}, "4000000"), ({"CHUNK_TARGET_BYTES": ""}, "4000000"),
                                      ({"CHUNK_TARGET_BYTES": "123456"}, "123456")):
            with self.subTest(environment=environment):
                cli = nk_cli._package_codegen_options(manifest, environment)
                with mock.patch.dict(os.environ, environment, clear=True):
                    planner = title_codegen_plan._cache_codegen_options(
                        plan, selected_optional=set(), funcs_per_chunk=2000
                    )
                self.assertEqual(cli["chunk_target_bytes"], expected)
                self.assertEqual(planner["chunk_target_bytes"], expected)


class DecryptedElfRefusalTests(unittest.TestCase):
    def test_unusable_eboot_elf_points_at_the_users_own_copy(self) -> None:
        """Nakagawa never decrypts and reads no key file, so the refusal of an
        unusable EBOOT.elf names the only next step: a valid one from the
        user's own copy (it used to suggest removing it for a key route)."""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "EBOOT.elf"
            source.write_bytes(b"not an ELF executable\n")
            with self.assertRaises(nk_cli.PackageBuildError) as raised:
                nk_cli._copy_decrypted_elf(source, Path(scratch) / "cache" / "EBOOT.elf")
        message = str(raised.exception)
        self.assertIn("valid decrypted EBOOT.elf from your own copy", message)
        self.assertIn("the player decrypts the disc's own", message)
        self.assertNotIn("key", message.lower())

    def test_a_failed_copy_leaves_no_partial_eboot_elf(self) -> None:
        """A write or fsync error mid-copy removes EBOOT.elf.tmp from the package cache
        (audit 2026-11-17): only the refused-ELF branch used to."""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "EBOOT.elf"
            source.write_bytes(b"\x7fELF" + b"\0" * 4096)
            cache = Path(scratch) / "cache"
            with mock.patch.object(nk_cli.os, "fsync", side_effect=OSError("synthetic fsync failure")):
                with self.assertRaisesRegex(nk_cli.PackageBuildError, "synthetic fsync failure"):
                    nk_cli._copy_decrypted_elf(source, cache / "EBOOT.elf")
            self.assertEqual(sorted(path.name for path in cache.iterdir()), [])


def _tools_imports(path: Path, tools: Path) -> set[str]:
    """The files under ``tools`` that ``path`` imports anywhere in it, functions included.

    Read from the source, not by running it. An ``if TYPE_CHECKING:`` body never runs, so it does
    not count; its ``else`` does."""
    names: set[str] = set()
    pending: list[ast.AST] = [ast.parse(path.read_text(encoding="utf-8"), filename=str(path))]
    while pending:
        node = pending.pop()
        if isinstance(node, ast.If) and ast.unparse(node.test) in ("TYPE_CHECKING", "typing.TYPE_CHECKING"):
            pending.extend(node.orelse)
            continue
        pending.extend(ast.iter_child_nodes(node))
        if isinstance(node, ast.Import):
            names.update(alias.name for alias in node.names)
        elif isinstance(node, ast.ImportFrom):
            package = path.relative_to(tools).parts[:-1]
            parent = package[:len(package) - node.level + 1] if node.level else ()
            module = ".".join((*parent, *([node.module] if node.module else [])))
            names.add(module)
            names.update(f"{module}.{alias.name}" if module else alias.name for alias in node.names)
        elif isinstance(node, ast.Call) and ast.unparse(node.func) in (
                "__import__", "import_module", "importlib.import_module", "runpy.run_path", "runpy.run_module"):
            raise AssertionError(f"{path.name}:{node.lineno} imports by a computed name, which this walk cannot follow")
    files: set[str] = set()
    for name in names:
        parts = name.removeprefix("tools.").split(".")
        for end in range(1, len(parts) + 1):
            module_path = tools.joinpath(*parts[:end])
            for file in (module_path.with_suffix(".py"), module_path / "__init__.py"):
                if file.is_file():
                    files.add(file.relative_to(tools).as_posix())
    return files


class AnalyzerSourcesKeyTests(unittest.TestCase):
    """The analyzer cache key covers every analyzer source file, not only analyze.py (#1531), and
    every other file that decides the generated code (#5696)."""

    TOOLS = Path(__file__).resolve().parent

    #: The files with a digest of their own in the key (codegen_sha256, planner_sha256).
    OWN_DIGEST = ("codegen.py", "title_codegen_plan.py")

    #: What the generator imports that the digest leaves out on purpose, and why. The walk does not
    #: go on through these.
    LEFT_OUT = {
        "codegen_llvm.py": "writes only --backend=llvm output, whose key names it (LLVM_BACKEND_SOURCES)",
        "makefile_text.py": "read by compat_overrides' test-reference census, which codegen never calls",
        "nk_core/__init__.py": "names the package's modules and holds no build step",
        "nk_core/package_cache.py": "the key itself; the options and flags it picks are recorded in the key",
        "nk_core/plain_names.py": "gives folders another name for Make; the files in them are the same",
        "make_app_icon.py": "names the version of Nakagawa that made the build, in builder.txt",
        "hle_manifest.py": "sorts imports for the build report's list of unsupported ones",
        "import_audit.py": "sorts imports for the build report's list of unsupported ones",
        "nk_doctor_checks.py": "checks for the PC's libraries before a build",
        "nk_powershell.py": "sets the environment for PowerShell",
        "package_notices.py": "writes the licence notices beside the package",
        "publication_policy.py": "used by the public title catalog, not by a build",
    }

    def generator_files(self, *roots: str) -> tuple[set[str], set[str]]:
        """What ``roots`` import, directly or through another file (themselves included), and the
        LEFT_OUT files met on the way."""
        found: set[str] = set()
        left_out: set[str] = set()
        pending = list(roots)
        while pending:
            name = pending.pop()
            if name in self.LEFT_OUT:
                left_out.add(name)
            elif name not in found:
                found.add(name)
                pending.extend(_tools_imports(self.TOOLS / name, self.TOOLS))
        return found, left_out

    def translation_inputs(self) -> set[str]:
        """Record project files read by open() and pathlib during a synthetic translation."""
        import codegen
        from test_analyzer_span_scope import write_elf

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp).resolve()
            elf = work / "main.elf"
            # lv.s, jr ra, nop from test_codegen_vfpu_fallback.UnverifiedVfpuFormReportTests.
            write_elf(elf, words=(0x32 << 26, 0x03E00008, 0))
            # A previous translation in this process may have read a different table.
            with (mock.patch.object(codegen, "_PATTERNS_CACHE", [[]]),
                  mock.patch("builtins.open", wraps=open) as direct,
                  mock.patch("io.open", wraps=io.open) as via_path,
                  contextlib.redirect_stdout(io.StringIO()),
                  contextlib.redirect_stderr(io.StringIO()) as err):
                status = codegen.main(["codegen.py", str(elf), str(work / "game_recomp.c"),
                                       "--base=0", "--name-imports"])
            self.assertEqual(status, 0, err.getvalue())
            reads = set()
            for call in direct.call_args_list + via_path.call_args_list:
                path = Path(call.args[0]).resolve()
                if path.is_relative_to(ROOT) and not path.is_relative_to(work):
                    reads.add(path.relative_to(ROOT).as_posix())
            self.assertIn("src/rt/hle_evidence.h", reads)
            self.assertIn("tools/nid_corpus.json", reads)
            return reads

    def test_the_key_names_every_file_the_generator_imports(self) -> None:
        found, left_out = self.generator_files("analyze.py", *self.OWN_DIGEST)
        self.assertEqual(
            {"tools/" + name for name in found} | self.translation_inputs(),
            set(package_cache.ANALYZER_SOURCES) | {"tools/" + name for name in self.OWN_DIGEST},
            "add a missing file to package_cache.ANALYZER_SOURCES and to PACKAGE_ANALYZER_SOURCES in "
            "src/core/nk_title_manifest.c, or to LEFT_OUT here with the reason it cannot change the code")
        self.assertEqual(len(set(package_cache.ANALYZER_SOURCES)), len(package_cache.ANALYZER_SOURCES))
        self.assertEqual(left_out, set(self.LEFT_OUT), "LEFT_OUT names a file nothing imports")

    def test_the_walk_sees_an_import_inside_a_function(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(tmp)
            (tools / "pkg").mkdir()
            for name in ("top.py", "inner.py", "typed.py", "live.py", "pkg/__init__.py", "pkg/part.py"):
                (tools / name).write_text("", encoding="utf-8")
            root = tools / "root.py"
            root.write_text(
                "import os, top\nif TYPE_CHECKING:\n    import typed\nelse:\n    import live\n"
                "def f():\n    if os:\n        from inner import x\n    from pkg import part\n", encoding="utf-8")
            self.assertEqual(_tools_imports(root, tools),
                             {"top.py", "inner.py", "live.py", "pkg/__init__.py", "pkg/part.py"})
            (tools / "pkg" / "part.py").write_text("from . import other\nfrom .. import top\n", encoding="utf-8")
            (tools / "pkg" / "other.py").write_text("", encoding="utf-8")
            self.assertEqual(_tools_imports(tools / "pkg" / "part.py", tools),
                             {"pkg/__init__.py", "pkg/other.py", "top.py"})
            root.write_text("def f(name):\n    return importlib.import_module(name)\n", encoding="utf-8")
            with self.assertRaisesRegex(AssertionError, "computed name"):
                _tools_imports(root, tools)

    def test_the_make_rules_depend_on_every_file_codegen_imports(self) -> None:
        text = (self.TOOLS.parent / "mk" / "pipeline.mk").read_text(encoding="utf-8").replace("\\\n", " ")
        sources = re.search(r"^CODEGEN_SOURCES := \$\(addprefix tools/,([^)]*)\)$", text, re.M)
        assert sources is not None
        self.assertEqual(set(sources.group(1).split()), self.generator_files("codegen.py")[0])
        data = re.findall(r"^CODEGEN_SOURCES \+= (.*)$", text, re.M)
        self.assertLessEqual(self.translation_inputs() - {"tools/" + name for name in sources.group(1).split()},
                             set(" ".join(data).split()))
        self.assertRegex(text, r"(?m)^\$\(BUILD_DIR\)/\$\(GAME_NAME\)_recomp\.c: .*\$\(CODEGEN_SOURCES\)")

    def digest_after(self, edit_name: str | None) -> str:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in package_cache.ANALYZER_SOURCES:
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("# " + name + "\n", encoding="utf-8")
            if edit_name is not None:
                with (root / edit_name).open("a", encoding="utf-8") as handle:
                    handle.write("# edited\n")
            return str(package_cache.analyzer_sources_sha256(root))

    def test_a_change_to_any_analyzer_source_changes_the_key(self) -> None:
        base = self.digest_after(None)
        self.assertEqual(base, self.digest_after(None))
        for name in package_cache.ANALYZER_SOURCES:
            with self.subTest(name=name):
                self.assertNotEqual(base, self.digest_after(name))

    def test_both_key_builders_use_the_analyzer_sources(self) -> None:
        for module in (nk_cli, title_codegen_plan):
            self.assertIsNotNone(module.__file__)
            source = Path(str(module.__file__)).read_text(encoding="utf-8")
            with self.subTest(module=module.__name__):
                self.assertIn("analyzer_sources_sha256(", source)
                self.assertNotIn('sha256_file(ROOT / "tools" / "analyze.py")', source)


def _write_synthetic_capture(folder: Path, target: int, words: tuple[int, ...]) -> Path:
    """A synthetic code capture (tools/code_capture.py format) under the name the runtime gives
    its bytes. No game bytes: the words are made up."""
    import code_capture

    data = b"".join(word.to_bytes(4, "little") for word in words)
    capture = code_capture.Capture(load=target, target=target, pc=target, ra=0, data=data)
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / str(code_capture.capture_file_name(capture))
    path.write_bytes(code_capture.capture_bytes(capture))
    return path


class CodeCaptureBuildRouteTests(unittest.TestCase):
    """The player's BUILD PACKAGE translates the code captures its runs recorded (#4010), with
    the same check as bring-up, on synthetic captures; the stages after the identity are faked
    at the cache check, where the build's codegen arguments and cache options are read."""

    DISC = "ULUS99998"
    MANIFEST = {"executable": {"base": 0x08804000, "entry": 0x08804100}}
    PLAN = {
        "environment": {"GAME_BASE": "0x08804000", "GAME_ENTRY": "0x08804100", "TITLE_EXTRA_SPANS": ""},
        "codegen_profile": "none",
    }

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.user_root = self.root / "user-data"
        self.user_root.mkdir()
        self.folder = nk_cli.bringup_capture_dir(self.user_root, self.DISC)
        environment = mock.patch.dict(os.environ, {}, clear=False)
        environment.start()
        self.addCleanup(environment.stop)
        os.environ.pop("CODEGEN_USER_ARGS", None)
        self.entry: dict[str, Any] = {}

    def _build(self, *, translate=None, **extra: Any) -> dict[str, Any]:
        import argparse
        import contextlib
        import io

        seen: dict[str, Any] = {"cache_checks": 0}
        user_root = self.user_root

        def preflight(st: Any) -> None:
            # The real preflight's last check (_package_preflight); the rest needs a disc image.
            st.code_captures = nk_cli._package_code_captures(st, user_root)
            st.entry = self.entry
            st.user_root = user_root
            st.cache_dir = user_root / "cache" / "packages" / self.DISC

        def cache_check(st: Any) -> int:
            seen["cache_checks"] += 1
            seen["user_args"] = os.environ.get("CODEGEN_USER_ARGS")
            seen["options"] = nk_cli._package_codegen_options(self.MANIFEST, dict(os.environ))
            if seen["user_args"] and "--code-capture-list=" in seen["user_args"]:
                listing = Path(seen["user_args"].split("--code-capture-list=")[1].split()[0])
                seen["listed"] = listing.read_text(encoding="utf-8").splitlines()
            if translate:
                translate()
            return 0

        progress = self.root / f"progress-{len(list(self.root.iterdir()))}.jsonl"
        log_file = progress.with_suffix(".log")
        args = argparse.Namespace(
            disc_id=self.DISC.lower(), user_data_root=self.user_root, module_dir=None,
            psp_header=None, instruction_trace=False, register_local_compatibility_record=False,
            progress_json=progress, log_file=log_file, **extra,
        )
        stderr = io.StringIO()
        callers_value = os.environ.get("CODEGEN_USER_ARGS")
        with mock.patch.object(nk_cli, "_package_preflight", side_effect=preflight), \
                mock.patch.object(nk_cli, "_package_extract"), \
                mock.patch.object(nk_cli, "_package_identity"), \
                mock.patch.object(nk_cli, "_package_cache_check", side_effect=cache_check), \
                contextlib.redirect_stderr(stderr):
            seen["status"] = nk_cli.cmd_build_package(args)
        self.assertEqual(os.environ.get("CODEGEN_USER_ARGS"), callers_value,
                         "the build restores the variable")
        if callers_value is None:
            self.assertNotIn("CODEGEN_USER_ARGS", os.environ, "the build restores the variable")
        seen["stderr"] = stderr.getvalue()
        seen["log"] = log_file.read_text(encoding="utf-8") if log_file.exists() else ""
        seen["events"] = ([json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
                          if progress.exists() else [])
        return seen

    @staticmethod
    def _codegen_args(paths: list[Path]) -> str:
        return " ".join(f"--code-capture={path.as_posix()}" for path in paths)

    def test_make_translates_200_captures_with_the_old_key(self):
        self._translate_captures("Jane $HOME # & 雪")

    def test_make_translates_captures_under_parentheses(self):
        self._translate_captures("Jane(2)")

    def _translate_captures(self, folder):
        # #6307, the project's display-smoke guest and synthetic capture format.
        from test_player_package_route import display_smoke_generator

        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("needs make")
        self.user_root = self.root / folder
        self.folder = nk_cli.bringup_capture_dir(self.user_root, self.DISC)
        captures = [_write_synthetic_capture(self.folder, 0x08A10000 + i * 16, (0x03E00008, 0))
                    for i in range(200)]
        self.entry["learn_from_play"] = True
        manifest = ROOT / "assets" / "titles" / "synthetic.json"
        base = json.loads(manifest.read_bytes())["executable"]["base"]
        (self.folder.parent / "miss-1.txt").write_text(f"0x{base:x}\n")
        elf = self.user_root / "game.elf"
        elf.write_bytes(display_smoke_generator.build_prx())
        out = self.user_root / "stage"

        def translate() -> None:
            result = subprocess.run(
                [sys.executable, "tools/title_codegen_plan.py", str(manifest), "--package", "--aot-stage",
                 "--game-elf", str(elf), "--output-dir", str(out), "--python-command", sys.executable,
                 "--make-command", make], cwd=ROOT, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            command, = [line for line in result.stdout.splitlines() if "codegen.py --env-elf" in line]
            self.assertLess(len(command), 8191)
            coverage = json.loads((out / "synthetic_recomp_coverage.json").read_bytes())["total"]
            self.assertEqual(coverage["code_captures"]["applied"], 200)
            self.assertEqual(coverage["miss_seeds"]["known"], 1)
            stage = json.loads((out / package_cache.COMPLETION_MANIFEST).read_bytes())
            # The old spelling needs a folder Make can read.
            old = shutil.copytree(self.folder.parent, self.root / "old")
            legacy = " ".join(f'--code-capture="{old.as_posix()}/captures/{p.name}"' for p in captures)
            legacy += f' --miss-seeds="{old.as_posix()}/seeds.txt"'

            def key():
                return nk_cli._current_package_cache_key(
                    json.loads(manifest.read_bytes()), manifest, package_cache.sha256_file(elf),
                    None, None, stage["title_input_identity"])

            self.assertEqual(key(), stage["cache_key"])
            with mock.patch.object(nk_cli, "_runtime_build_environment",
                                   return_value=dict(os.environ, CODEGEN_USER_ARGS=legacy)):
                self.assertEqual(key(), stage["cache_key"])
            captures[0].write_bytes(captures[1].read_bytes())
            self.assertNotEqual(key(), stage["cache_key"])

        seen = self._build(translate=translate)
        self.assertEqual(seen["status"], 0, seen["stderr"])
        self.assertEqual(seen["listed"], [path.as_posix() for path in captures])

    def test_bad_capture_lists_stop_the_key_and_translation(self):
        import codegen

        listing = self.root / "captures.txt"
        option = f"--code-capture-list={listing.as_posix()}"
        piece = _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        gone = self.root / "gone.nkcap"
        for data, name in ((None, listing.name), (b"\xff", listing.name), (b"", listing.name),
                           (b"relative.nkcap\n", listing.name), (f"{piece}\n\n{piece}\n".encode(), listing.name),
                           (f"{gone}\n".encode(), gone.name), ("directory", listing.name)):
            with self.subTest(data=data):
                if data == "directory":
                    listing.unlink()
                    listing.mkdir()
                elif isinstance(data, bytes):
                    listing.write_bytes(data)
                with self.assertRaisesRegex(package_cache.CodeCaptureCacheError, name):
                    package_cache.code_capture_options(f'"{option}"', repository_root=ROOT)
                with contextlib.redirect_stderr(io.StringIO()) as errors:
                    self.assertEqual(codegen.main(["codegen", "game.elf", "out.c", option]), 2)
                self.assertIn(name, errors.getvalue())

    def test_play_seeds_are_private_sorted_and_opt_in(self):
        folder = self.folder.parent
        folder.mkdir(parents=True)
        run = folder / "miss-1.txt"
        run.write_text("0x10028\n0x10000\n0x10028\n")
        self.assertIsNone(self._build()["user_args"])
        self.entry["learn_from_play"] = True
        first = self._build()
        self.assertIn("--miss-seeds=", first["user_args"])
        self.assertEqual(first["options"]["miss_seeds"], 2)
        self.assertNotIn(str(folder), str(first["options"]))
        run.write_text("0x10000\n")
        self.assertEqual(self._build()["options"], first["options"])
        run.write_text("0x10004\n")
        self.assertNotEqual(self._build()["options"], first["options"])
        kept = self._build()["options"]
        short, large, other = "it is cut short", "it is over 32 KiB", "it isn't a list of code addresses"
        for bad, why in ((b"", short), (b"# miss_targets=2 entry_points_overflow=0\n0x10008\n", short),
                         (b"0x10008\n0x1000", short), (b"0x10008\n" * 4097, large), (b"broken\n", other),
                         (b"\xff\n", other), (bytes(4096), other),   # the last: zeros after a power cut
                         (b"# entry_points_overflow=" + b"9" * 5000 + b"\n", other)):
            with self.subTest(list=bad[:40]):
                run.write_bytes(bad)
                seen = self._build()
                self.assertEqual(seen["options"], kept)
                self.assertIn(f"Left out miss-1.txt: {why}.\n", seen["stderr"])
                self.assertFalse(run.exists())
        # Another program holds the list: the build goes on without it, and the list waits.
        run.write_text("0x1000c\n")
        read: Callable[[Path], bytes] = Path.read_bytes

        def held(path: Path) -> bytes:
            if path.name == run.name:
                raise PermissionError(13, "in use", str(path))
            return read(path)

        with mock.patch.object(Path, "read_bytes", held):
            seen = self._build()
        self.assertEqual((seen["status"], seen["options"]), (0, kept))
        self.assertIn("miss-1.txt can't be read now", seen["stderr"])
        self.assertTrue(run.exists())
        with run.open("rb"):   # Windows can read this one, not remove it
            self.assertEqual(self._build()["options"]["miss_seeds"], kept["miss_seeds"] + 1)
        # The longest list a game can write, half of the runtime's table in Windows lines, is taken.
        table = re.search(r"#define SR_EXEC_ENTRY_POINT_SLOTS (\d+)u",
                          (ROOT / "src" / "rt" / "perf.c").read_text(encoding="utf-8"))
        most = int(table[1]) // 2
        run.write_bytes(b"".join(
            [b"# nakagawa-miss-seeds-v1\r\n",
             b"# miss_targets=%d entry_points_overflow=18446744073709551615\r\n" % most,
             *(b"0x%08x\r\n" % (0x10000 + 4 * i) for i in range(most))]))
        self.assertEqual(self._build()["options"]["miss_seeds"], most)
        self.entry["learn_from_play"] = False
        self.assertIsNone(self._build()["user_args"])

    def test_unusable_play_notes_name_the_setting_and_keep_the_cause_in_the_log(self):
        """Five causes, one thing to do. The build's log says which it was."""
        folder = self.folder.parent
        folder.mkdir(parents=True)
        self.entry["learn_from_play"] = True
        seeds, run = folder / "seeds.txt", folder / "miss-1.txt"

        def many() -> None:
            for i in range(9):
                (folder / f"miss-{i}.txt").write_text("0x10000\n")

        for cause, arrange in (
                ("Too many code path lists.", many),
                ("The code path list must be a regular file.", run.mkdir),
                ("The code path list is too large.", lambda: seeds.write_bytes(bytes(2097153))),
                ("Could not read the saved code addresses.", lambda: seeds.write_text("broken\n")),
                ("The code path list is full.", lambda: seeds.write_text(
                    "".join(f"0x{0x10000 + 4 * i:x}\n" for i in range(65537))))):
            with self.subTest(cause=cause):
                for old in folder.glob("*.txt"):
                    old.rmdir() if old.is_dir() else old.unlink()
                arrange()
                seen = self._build()
                self.assertEqual(seen["status"], 1)
                self.assertIn(f"{cause}\n", seen["stderr"])
                self.assertIn("Package build refused: Nakagawa can't use the notes it kept while you played this game. "
                              "Turn off Learn from play on the game's page, then build again.\n", seen["stderr"])

    def test_only_new_proved_entries_offer_a_rebuild(self):
        # The frame and closure contract of docs/DEBUGGING.md, on our synthetic ELF.
        from test_miss_seeds import ENTRY, TARGET, WORDS, _synthetic_elf

        folder = self.folder.parent
        folder.mkdir(parents=True)
        self.entry["learn_from_play"] = True
        cache = self.user_root / "cache" / "packages" / self.DISC
        cache.mkdir(parents=True)
        (cache / "manifest.json").write_text(json.dumps({"executable": {"base": ENTRY}}))
        (cache / "selected.elf").write_bytes(_synthetic_elf(WORDS, ENTRY))
        run = folder / "miss-1.txt"
        bad = _write_synthetic_capture(self.folder, 0x08A10000, (0x4C000000, 0))
        run.write_text("0x10000\n0x10014\n0x10029\n0x20000\n")
        nk_cli._review_play(self.user_root, self.DISC)
        self.assertFalse((folder / "rebuild").exists())
        run.write_text(f"0x{TARGET:x}\n")
        nk_cli._review_play(self.user_root, self.DISC)
        self.assertTrue((folder / "rebuild").is_file())
        evidence = json.loads((folder / "review.json").read_bytes())
        self.assertEqual(evidence["code_captures"][bad.name], "no-translation")
        self.assertEqual(evidence["executable_ranges"], [[ENTRY, ENTRY + 4 * len(WORDS)]])
        review = evidence["miss_seeds"]
        self.assertEqual(review["0x00010000"], "known")
        self.assertIn("not-callable", review["0x00010014"])
        self.assertEqual(review["0x00010029"], "unaligned")
        self.assertEqual(review["0x00020000"], "outside-executable-ranges")
        self.assertEqual(review["0x00010028"], "applied")
        self.assertEqual(self._build()["status"], 0)
        run.write_text(f"0x{TARGET:x}\n")
        nk_cli._review_play(self.user_root, self.DISC)
        self.assertFalse((folder / "rebuild").exists())

    def test_build_package_translates_the_titles_recorded_captures_in_name_order(self) -> None:
        later = _write_synthetic_capture(self.folder, 0x08A20000, (0x03E00008, 0))
        first = _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        (self.folder / "code_capture_08a30000_0000000000000000.nkcap.part").write_bytes(b"partial")
        seen = self._build()
        self.assertEqual(seen["status"], 0, seen["stderr"])
        self.assertEqual(seen["listed"], [first.as_posix(), later.as_posix()])
        self.assertEqual(seen["options"]["code_captures"], 2)
        self.assertIn(f"CODE_CAPTURES: translating 2 recorded code capture(s) of {self.DISC}",
                      seen["log"])

    def test_private_paths_stay_out_of_the_recipe(self) -> None:
        self.user_root = self.root / "Jane `id` Doe" / "user-data"
        self.folder = nk_cli.bringup_capture_dir(self.user_root, self.DISC)
        captures = [_write_synthetic_capture(self.folder, target, (0x03E00008, 0))
                    for target in (0x08A10000, 0x08A20000)]
        self.entry["learn_from_play"] = True
        (self.folder.parent / "miss-1.txt").write_text("0x10028\n")
        seen = self._build()
        self.assertEqual(seen["status"], 0, seen["stderr"])
        self.assertEqual(seen["listed"], [path.as_posix() for path in captures])
        self.assertEqual(seen["options"]["code_captures"], 2)
        self.assertEqual(seen["options"]["miss_seeds"], 1)
        self.assertNotIn("Jane", seen["user_args"])

    def test_a_title_without_captures_builds_exactly_as_before(self) -> None:
        stock = nk_cli._package_codegen_options(self.MANIFEST, dict(os.environ))
        for make_folder in (False, True):
            with self.subTest(empty_folder=make_folder):
                if make_folder:
                    self.folder.mkdir(parents=True)
                seen = self._build()
                self.assertEqual(seen["status"], 0, seen["stderr"])
                self.assertIsNone(seen["user_args"])
                self.assertEqual(seen["options"], stock)
                self.assertNotIn("code_captures", seen["options"])
                self.assertNotIn("CODE_CAPTURES", seen["log"])

    def test_a_new_capture_changes_the_key_and_an_unchanged_set_keeps_it(self) -> None:
        _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        digest = lambda seen: package_cache.build_cache_key(  # noqa: E731
            input_hashes={"executable": {"sha256": "1" * 64}, "manifest": {"sha256": "2" * 64},
                          "modules": [], "psp_header": None},
            codegen_options=seen["options"], analyzer_sha256="3" * 64, codegen_sha256="4" * 64,
            compiler="gcc", target="x86_64-w64-mingw32", runtime_source_digest="5" * 64,
        )["aot"]["digest"]
        one = digest(self._build())
        self.assertEqual(digest(self._build()), one, "an unchanged set reuses the cached package")
        _write_synthetic_capture(self.folder, 0x08A20000, (0x03E00008, 0))
        self.assertNotEqual(digest(self._build()), one, "a new capture rebuilds")

    def test_a_damaged_capture_is_refused_by_name_and_nothing_is_built(self) -> None:
        _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        damaged = self.folder / "code_capture_08a20000_0123456789abcdef.nkcap"
        damaged.write_bytes(b"NKCODE01" + bytes(28))
        seen = self._build()
        self.assertEqual(seen["status"], 1)
        self.assertEqual(seen["cache_checks"], 0, "no stage after the identity ran")
        self.assertIn(f"PACKAGE_CODE_CAPTURE_INVALID: Recorded code capture {damaged.name} is "
                      "damaged", seen["stderr"])
        self.assertEqual(seen["events"][-1]["status"], "FAIL")
        self.assertIn("PACKAGE_CODE_CAPTURE_INVALID", seen["events"][-1]["message"])

    def test_a_capture_whose_name_does_not_match_its_bytes_is_refused(self) -> None:
        real = _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        foreign = self.folder / "code_capture_08a10000_0000000000000001.nkcap"
        real.rename(foreign)
        seen = self._build()
        self.assertEqual(seen["status"], 1)
        self.assertEqual(seen["cache_checks"], 0)
        self.assertIn(f"PACKAGE_CODE_CAPTURE_INVALID: Recorded code capture {foreign.name} does not "
                      f"hold the bytes its name records (its contents would be named {real.name})",
                      seen["stderr"])

    def test_a_set_the_caller_checked_is_used_as_given(self) -> None:
        # Bring-up hands over the set its round checked; the build does not read the folder again.
        given = _write_synthetic_capture(self.root / "elsewhere", 0x08A10000, (0x03E00008, 0))
        (self.folder).mkdir(parents=True)
        (self.folder / "code_capture_08a20000_0123456789abcdef.nkcap").write_bytes(b"damaged")
        seen = self._build(code_captures=[given])
        self.assertEqual(seen["status"], 0, seen["stderr"])
        self.assertEqual(seen["listed"], [given.as_posix()])

    def test_the_callers_own_codegen_arguments_are_kept_and_restored(self) -> None:
        # A value the caller set (here an --omit-aot) stays in front of the captures during the
        # build and is the variable's value again afterwards, captures or none.
        callers = "--omit-aot=0x08804000"
        os.environ["CODEGEN_USER_ARGS"] = callers
        seen = self._build()
        self.assertEqual(seen["status"], 0, seen["stderr"])
        self.assertEqual(seen["user_args"], callers)
        capture = _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        seen = self._build()
        self.assertEqual(seen["status"], 0, seen["stderr"])
        self.assertTrue(seen["user_args"].startswith(f"{callers} --code-capture-list="))
        self.assertEqual(seen["listed"], [capture.as_posix()])
        self.assertEqual(seen["options"]["code_captures"], 1)
        self.assertEqual(os.environ.get("CODEGEN_USER_ARGS"), callers)

    def test_the_callers_value_is_restored_when_the_build_fails(self) -> None:
        callers = "--omit-aot=0x08804000"
        capture = _write_synthetic_capture(self.folder, 0x08A10000, (0x03E00008, 0))
        with mock.patch.dict(os.environ, {"CODEGEN_USER_ARGS": callers}):
            with self.assertRaises(RuntimeError):
                with nk_cli._code_captures_in_codegen_args([capture]):
                    self.assertTrue(os.environ["CODEGEN_USER_ARGS"].startswith(f"{callers} --code-capture-list="))
                    raise RuntimeError("the build stopped")
            self.assertEqual(os.environ.get("CODEGEN_USER_ARGS"), callers)
        os.environ.pop("CODEGEN_USER_ARGS", None)
        with self.assertRaises(RuntimeError):
            with nk_cli._code_captures_in_codegen_args([capture]):
                raise RuntimeError("the build stopped")
        self.assertNotIn("CODEGEN_USER_ARGS", os.environ)

    def test_both_cache_keys_use_the_capture_content_across_folders(self) -> None:
        manifest_path = self.root / "synthetic.json"
        manifest_path.write_text(json.dumps(self.MANIFEST), encoding="utf-8")
        inputs: dict[str, object] = {
            "manifest": {"sha256": package_cache.sha256_file(manifest_path)},
            "executable": {"sha256": "1" * 64},
            "modules": [], "psp_header": None,
        }

        identity = package_cache.build_title_input_identity(
            manifest={"id": "synthetic-cache-test", "schema_version": 1},
            executable_name="EBOOT.BIN", executable_sha256="1" * 64, modules=[],
        )

        def build_options(folder: str, words: tuple[int, ...], *, separate: bool = False):
            capture = _write_synthetic_capture(self.root / folder, 0x08A10000, words)
            capture_arg = f'--code-capture "{capture.as_posix()}"' if separate else self._codegen_args([capture])
            environment = {"CODEGEN_USER_ARGS": f"--omit-aot=0x08804200 {capture_arg}"}
            with (
                mock.patch.dict(os.environ, environment),
                mock.patch.object(nk_cli, "_runtime_build_environment", return_value=dict(os.environ)),
                mock.patch.object(package_cache, "compiler_identity", return_value="synthetic-compiler"),
                mock.patch.object(package_cache, "compiler_target", return_value="synthetic-target"),
            ):
                cli = nk_cli._current_package_cache_key(
                    self.MANIFEST, manifest_path, "1" * 64, None, None, identity,
                )
                planner, options, _ = title_codegen_plan._cache_key_for_build(
                    input_hashes=inputs, title_input_identity=identity, plan=self.PLAN,
                    selected_optional=set(), funcs_per_chunk=nk_cli._package_codegen_options(
                        self.MANIFEST, environment,
                    )["funcs_per_chunk"], compiler_name="gcc",
                )
            self.assertEqual(cli, planner)
            self.assertEqual(options["code_captures"], 1)
            metadata = json.dumps(package_cache.cache_metadata(planner, options))
            self.assertNotIn(folder, metadata)
            self.assertIn("--omit-aot=0x08804200", metadata)
            return planner

        key = build_options("synthetic-original", (0x03E00008, 0))
        self.assertEqual(key, build_options("synthetic moved", (0x03E00008, 0), separate=True))
        self.assertNotEqual(key, build_options("synthetic-changed", (0x03E00008, 1)))

    def test_both_option_builders_count_captures_identically(self) -> None:
        paths = [_write_synthetic_capture(self.folder, target, (0x03E00008, 0))
                 for target in (0x08A10000, 0x08A20000)]
        for environment in ({}, {"CODEGEN_USER_ARGS": "--omit-aot=0x1"},
                            {"CODEGEN_USER_ARGS": self._codegen_args(paths)}):
            with self.subTest(environment=environment):
                cli = nk_cli._package_codegen_options(self.MANIFEST, environment)
                with mock.patch.dict(os.environ, environment, clear=True):
                    planner = title_codegen_plan._cache_codegen_options(
                        self.PLAN, selected_optional=set(), funcs_per_chunk=2000
                    )
                self.assertEqual(cli.get("code_captures"), planner.get("code_captures"))
                if "--code-capture=" in environment.get("CODEGEN_USER_ARGS", ""):
                    self.assertEqual(cli["code_captures"], 2)
                else:
                    self.assertNotIn("code_captures", cli)
                    self.assertNotIn("code_captures", planner)


if __name__ == "__main__":
    unittest.main()
