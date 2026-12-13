# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Synthetic, retail-free hostile coverage for tools/validate_assets.py.

Every fixture here is generated in-process or in a temporary directory.  No
archive, texture, name, or hash from a retail title appears in this file.

The contract under test (issue #376) is fail-closed asset verification:

- a discovered inventory_map.json that cannot be read, parsed, or validated
  against the extractor's schema must fail the run, never disappear into it;
- zero successfully parsed inventories cannot report SUCCESS;
- a .gim-classified asset with an invalid or truncated GIM header is a
  corruption failure, not a successful palette skip;
- GIM block fields are bounds-checked before every read, with the offending
  block in the diagnostic.

Each scenario asserts the process exit status as well as the printed
diagnostics, so a visible error can never coexist with exit 0.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).resolve().parent / "validate_assets.py"


def _load_module():
    spec = importlib.util.spec_from_file_location("validate_assets_under_test", SCRIPT)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


va = _load_module()


# ---------------------------------------------------------------------------
# Fixture builders (all bytes synthetic)
# ---------------------------------------------------------------------------


def _block(block_id: int, content: bytes, *, header_size: int = 16, size: int | None = None) -> bytes:
    actual_size = 16 + len(content) if size is None else size
    header = bytearray(16)
    struct.pack_into("<H", header, 0, block_id)
    struct.pack_into("<I", header, 4, actual_size)
    struct.pack_into("<I", header, 12, header_size)
    return bytes(header) + content


def _image_block(*, fmt: int = 5, raw: bytes = b"\x00\x01\x02\x03") -> bytes:
    content = bytearray(36)
    struct.pack_into("<H", content, 4, fmt)
    struct.pack_into("<I", content, 28, 36)
    struct.pack_into("<I", content, 32, 36 + len(raw))
    return _block(0x0004, bytes(content) + raw)


def _palette_block(*, raw: bytes = b"\x00\x00\xff\xff", start: int = 36, end: int | None = None) -> bytes:
    content = bytearray(36)
    struct.pack_into("<I", content, 28, start)
    struct.pack_into("<I", content, 32, start + len(raw) if end is None else end)
    return _block(0x0005, bytes(content) + raw)


def _gim(*blocks: bytes) -> bytes:
    return b"MIG.00.1PSP" + b"\0" * 5 + b"".join(blocks)


VALID_T8_GIM = _gim(_image_block(fmt=5), _palette_block())


def _producer_inventory(**overrides) -> dict:
    """The exact shape tools/extract_xb.py process_extracted_directory writes."""
    inv = {
        "textures": [],
        "sounds": [],
        "scene_graphs": [],
        "other": [{"name": "data.bin", "path": "data.bin", "size_bytes": 8}],
        "rejected": [],
    }
    inv.update(overrides)
    return inv


def _write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def _write_json(path: Path, payload) -> None:
    _write_bytes(path, json.dumps(payload, indent=4).encode("utf-8"))


def _write_inventory(root: Path, subdir: str, *, inv=None, raw=None) -> Path:
    """Materialize one archive directory containing an inventory_map.json."""
    target = root / subdir
    target.mkdir(parents=True, exist_ok=True)
    inv_path = target / "inventory_map.json"
    if raw is not None:
        inv_path.write_bytes(raw)
    else:
        _write_json(inv_path, inv if inv is not None else _producer_inventory())
    return inv_path


def _clean_tree(root: Path) -> Path:
    """One valid archive: a T8 texture, an SGD with a resolvable stream link,
    and a stream file.  Returns the archive directory."""
    archive = root / "archive_a"
    _write_bytes(archive / "tex.gim", VALID_T8_GIM)
    _write_bytes(archive / "music" / "jingle.at3", b"synthetic stream bytes")
    _write_bytes(
        archive / "bgm.sgd",
        b"SYNTHETIC\0stream-table\0music/jingle.at3\0",
    )
    _write_json(archive / "inventory_map.json", _producer_inventory(
        textures=[{"name": "tex.gim", "path": "tex.gim", "size_bytes": len(VALID_T8_GIM)}],
        sounds=[
            {"name": "bgm.sgd", "path": "bgm.sgd", "size_bytes": 40},
            {"name": "jingle.at3", "path": "music/jingle.at3", "size_bytes": 21},
        ],
        other=[],
    ))
    return archive


def _write_reference(path: Path, mapping: dict | None = None) -> None:
    _write_json(path, mapping if mapping is not None else {})


def _md5_hex(data: bytes) -> str:
    return hashlib.md5(data, usedforsecurity=False).hexdigest()


def _sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _reference_digests(tree: Path, digest) -> dict:
    """Digest every asset of a clean tree under its reference key.

    Computed here, not by the validator, so the fixtures pin the on-disk format.
    """
    digests = {}
    for path in sorted(tree.rglob("*")):
        if path.is_file() and path.name != "inventory_map.json":
            digests[path.relative_to(tree).as_posix()] = digest(path.read_bytes())
    return digests


def _legacy_reference(tree: Path) -> dict:
    """The pre-versioned format: a flat {key: md5 hex} object."""
    return _reference_digests(tree, _md5_hex)


def _versioned_reference(tree: Path) -> dict:
    """The versioned format: SHA-256 digests with an explicit algorithm marker."""
    return {
        "format_version": 1,
        "algorithm": "sha256",
        "digests": _reference_digests(tree, _sha256_hex),
    }


def _run_validator(tree: Path, ref: Path, *extra: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, "-I", str(SCRIPT), "--dir", str(tree), "--reference", str(ref), *extra],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def _combined(process: subprocess.CompletedProcess) -> str:
    returned: str = process.stdout + process.stderr
    return returned


def _count(output: str, label: str) -> int:
    match = re.search(rf"{re.escape(label)}:\s+(\d+)", output)
    return int(match.group(1)) if match else -1


def _make_unreadable(path: Path):
    """Make ``path`` unreadable for the lifetime of the returned undo callable.

    Returns None when the host cannot produce an unreadable file without
    privileges (for example when running as root on POSIX).
    """
    if sys.platform == "win32":
        import ctypes

        kernel32 = ctypes.windll.kernel32
        kernel32.CreateFileW.restype = ctypes.c_void_p
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        handle = kernel32.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x80, None)
        invalid = ctypes.c_void_p(-1).value
        if handle in (None, invalid):
            return None
        try:
            with open(path, "rb"):
                pass
        except OSError:
            return lambda: kernel32.CloseHandle(handle)
        kernel32.CloseHandle(handle)
        return None

    os.chmod(path, 0)
    try:
        with open(path, "rb"):
            pass
    except OSError:
        return lambda: os.chmod(path, 0o644)
    os.chmod(path, 0o644)
    return None


# ---------------------------------------------------------------------------
# CLI-level hostile scenarios (exit status + diagnostics)
# ---------------------------------------------------------------------------


class ValidatorCliBase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.tree = self.base / "extracted"
        self.tree.mkdir()
        self.ref = self.base / "reference_hashes.json"
        self.addCleanup(self._tmp.cleanup)


class MalformedInventoryTests(ValidatorCliBase):
    def test_malformed_json_inventory_fails_with_status_and_message(self) -> None:
        _write_inventory(self.tree, "archive_bad", raw=b"{not json at all")
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Inventory Index Failures", out)
        self.assertIn("archive_bad", out)
        self.assertIn("malformed JSON", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Verification SUCCESS", out)
        self.assertNotIn("Traceback", out)

    def test_non_object_inventory_top_level_fails(self) -> None:
        _write_inventory(self.tree, "archive_bad", raw=b'["textures", "sounds"]')
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("top-level JSON value must be an object", out)
        self.assertIn("Verification FAILED", out)

    def test_unreadable_inventory_fails_closed(self) -> None:
        inv_path = _write_inventory(self.tree, "archive_locked")
        undo = _make_unreadable(inv_path)
        if undo is None:
            self.skipTest("host cannot produce an unreadable file without privileges")
        try:
            _write_reference(self.ref, {})
            proc = _run_validator(self.tree, self.ref)
        finally:
            undo()

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Inventory Index Failures", out)
        self.assertIn("archive_locked", out)
        self.assertIn("unreadable", out)
        self.assertNotIn(str(inv_path), out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_non_utf8_inventory_fails_closed(self) -> None:
        """A binary-corrupted inventory must report an inventory failure, not crash with a traceback."""
        _write_inventory(self.tree, "archive_bad", raw=b"\xff\xfe\x80\x81")
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Inventory Index Failures", out)
        self.assertIn("not valid UTF-8 text", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Traceback", out)


class SchemaInventoryTests(ValidatorCliBase):
    def test_wrong_category_shape_fails(self) -> None:
        _write_inventory(self.tree, "archive_bad", inv=_producer_inventory(textures={"a": 1}))
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("schema violations", out)
        self.assertIn("category 'textures' must be a list", out)
        self.assertIn("Verification FAILED", out)

    def test_item_with_wrong_value_shapes_fails(self) -> None:
        bad = _producer_inventory(other=[{
            "name": "data.bin",
            "path": "data.bin",
            "size_bytes": "8",
        }])
        _write_inventory(self.tree, "archive_bad", inv=bad)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        self.assertIn("'size_bytes' must be a non-negative integer", _combined(proc))

    def test_more_than_five_schema_violations_reports_truncation_count(self) -> None:
        """When an inventory has many schema errors, callers must see how many additional violations were omitted."""
        bad_items = [{"name": "", "path": f"f{i}.bin", "size_bytes": 1} for i in range(7)]
        _write_inventory(self.tree, "archive_bad", inv=_producer_inventory(other=bad_items))
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("schema violations", out)
        self.assertIn("(and 2 more)", out)


class MixedInventoryTests(ValidatorCliBase):
    def test_one_bad_inventory_among_good_ones_fails_the_whole_run(self) -> None:
        _clean_tree(self.tree)
        _write_inventory(self.tree, "archive_bad", raw=b"{ truncated")
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("archive_bad", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Verification SUCCESS", out)
        # The good inventory was still fully examined; coverage stays explicit.
        self.assertEqual(_count(out, "Inventories discovered"), 2)
        self.assertEqual(_count(out, "Inventories parsed"), 1)
        self.assertEqual(_count(out, "Inventories failed"), 1)
        self.assertNotIn("No inventory could be parsed", out)

    def test_all_inventories_bad_reports_zero_parsed_and_fails(self) -> None:
        _write_inventory(self.tree, "archive_bad1", raw=b"{ truncated")
        _write_inventory(self.tree, "archive_bad2", inv=_producer_inventory(textures=5))
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertEqual(_count(out, "Inventories discovered"), 2)
        self.assertEqual(_count(out, "Inventories parsed"), 0)
        self.assertEqual(_count(out, "Inventories failed"), 2)
        self.assertIn("No inventory could be parsed", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Verification SUCCESS", out)


class GimAssetTests(ValidatorCliBase):
    def test_truncated_gim_asset_is_a_failure_not_a_successful_skip(self) -> None:
        archive = _clean_tree(self.tree)
        truncated = b"MIG.00.1PSP"  # valid magic prefix, header cut short
        (archive / "broken.gim").write_bytes(truncated)
        inv = json.loads((archive / "inventory_map.json").read_text(encoding="utf-8"))
        inv["textures"].append({
            "name": "broken.gim", "path": "broken.gim", "size_bytes": len(truncated),
        })
        _write_json(archive / "inventory_map.json", inv)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Palette Integrity Failures", out)
        self.assertIn("broken.gim", out)
        self.assertIn("Truncated GIM header", out)
        self.assertNotIn("Skipped (not a valid GIM header)", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_gim_asset_with_invalid_magic_is_a_failure(self) -> None:
        archive = _clean_tree(self.tree)
        bogus = b"NOTGIMDATA" + b"\0" * 40
        (archive / "fake.gim").write_bytes(bogus)
        inv = json.loads((archive / "inventory_map.json").read_text(encoding="utf-8"))
        inv["textures"].append({
            "name": "fake.gim", "path": "fake.gim", "size_bytes": len(bogus),
        })
        _write_json(archive / "inventory_map.json", inv)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Invalid GIM header magic", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_uppercase_gim_extension_is_still_palette_checked(self) -> None:
        """PSP disc assets often use uppercase extensions; .GIM textures must still be palette-validated."""
        archive = _clean_tree(self.tree)
        bogus = b"NOTGIMDATA" + b"\0" * 40
        (archive / "BROKEN.GIM").write_bytes(bogus)
        inv = json.loads((archive / "inventory_map.json").read_text(encoding="utf-8"))
        inv["textures"].append({
            "name": "BROKEN.GIM", "path": "BROKEN.GIM", "size_bytes": len(bogus),
        })
        _write_json(archive / "inventory_map.json", inv)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Palette Integrity Failures", out)
        self.assertIn("BROKEN.GIM", out)
        self.assertIn("Invalid GIM header magic", out)


class SgdStreamTests(ValidatorCliBase):
    def test_sgd_referencing_a_missing_stream_fails(self) -> None:
        archive = _clean_tree(self.tree)
        (archive / "bgm.sgd").write_bytes(b"SYNTHETIC\0music/ghost.at3\0")
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Missing Sound Streams / Broken links", out)
        self.assertIn("music/ghost.at3", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_a_clean_tree_reports_zero_sound_link_failures(self) -> None:
        _clean_tree(self.tree)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 0, _combined(proc))
        self.assertEqual(_count(_combined(proc), "Sound link failures"), 0)

    def test_a_stream_at_the_tree_root_matches_by_full_path(self) -> None:
        # A root-level file is indexed as "root.at3", not "./root.at3", so a
        # reference to it is a full-path match and never an "ambiguous" one.
        archive = _clean_tree(self.tree)
        _write_bytes(self.tree / "root.at3", b"synthetic root stream")
        (archive / "bgm.sgd").write_bytes(b"SYNTHETIC\0root.at3\0music/ghost.at3\0")
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Missing target stream files: music/ghost.at3", out)
        self.assertNotIn("ambiguous basename matches", out)

    def test_stream_link_resolution_classes(self) -> None:
        # Passing link checks print nothing at the CLI level, so the match
        # classes are asserted directly against the checker.
        with tempfile.TemporaryDirectory() as tmp:
            sgd = Path(tmp) / "bgm.sgd"
            sgd.write_bytes(b"SYNTHETIC\0music/jingle.at3\0")

            ok, msg = va.check_sgd_stream_links(
                str(sgd), {"jingle.at3"}, {"music/jingle.at3"}
            )
            self.assertTrue(ok, msg)
            self.assertEqual(msg, "OK (verified 1 stream references)")

            ok, msg = va.check_sgd_stream_links(str(sgd), {"jingle.at3"}, set())
            self.assertTrue(ok, msg)
            self.assertIn("ambiguous basename matches: music/jingle.at3", msg)

            ok, msg = va.check_sgd_stream_links(str(sgd), set(), set())
            self.assertFalse(ok)
            self.assertEqual(msg, "Missing target stream files: music/jingle.at3")

    def test_normalize_asset_path_strips_prefixes_slashes_and_backslashes(self) -> None:
        """SGD stream paths from PSP archives use disc0:/, PSP_GAME/USRDIR/, leading slashes, and backslashes."""
        self.assertEqual(va._normalize_asset_path("music\\jingle.at3"), "music/jingle.at3")
        self.assertEqual(va._normalize_asset_path("disc0:/music/jingle.at3"), "music/jingle.at3")
        self.assertEqual(va._normalize_asset_path("disc0:music/jingle.at3"), "music/jingle.at3")
        self.assertEqual(
            va._normalize_asset_path("PSP_GAME/USRDIR/music/jingle.at3"),
            "music/jingle.at3",
        )
        self.assertEqual(va._normalize_asset_path("/music/jingle.at3"), "music/jingle.at3")
        self.assertEqual(
            va._normalize_asset_path("/PSP_GAME/USRDIR2/music/jingle.at3"),
            "psp_game/usrdir2/music/jingle.at3",
        )

    def test_sgd_psp_stream_paths_match_in_full(self) -> None:
        sgd = self.tree / "bgm.sgd"
        for target in (
            b"disc0:/PSP_GAME/USRDIR/music/jingle.at3",
            b"/PSP_GAME/USRDIR/music/jingle.at3",
            b"PSP_GAME\\USRDIR\\music\\jingle.at3",
            b"music\\jingle.at3",
        ):
            with self.subTest(target=target):
                sgd.write_bytes(b"SYNTHETIC\0" + target + b"\0")
                ok, msg = va.check_sgd_stream_links(
                    str(sgd), {"jingle.at3"}, {"music/jingle.at3"}
                )
                self.assertTrue(ok, msg)
                self.assertEqual(msg, "OK (verified 1 stream references)")

    def test_sgd_backslash_fallback_distinguishes_ambiguous_from_missing(self) -> None:
        archive = _clean_tree(self.tree)
        (archive / "bgm.sgd").write_bytes(
            b"\0".join((b"SYNTHETIC", rb"other\jingle.at3", rb"other\ghost.at3", b""))
        )
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        self.assertIn(
            r"Missing target stream files: other\ghost.at3 | ambiguous basename matches (kept): other\jingle.at3",
            _combined(proc),
        )

    def test_sgd_checks_all_supported_stream_extensions(self) -> None:
        """Stream link verification must guard .sgb, .vag, and .wav references, not only .at3."""
        for ext in (".sgb", ".vag", ".wav"):
            with self.subTest(ext=ext):
                with tempfile.TemporaryDirectory() as tmp:
                    sgd = Path(tmp) / "sfx.sgd"
                    target = f"sfx/clip{ext}"
                    sgd.write_bytes(b"SYNTHETIC\0" + target.encode("ascii") + b"\0")

                    ok, msg = va.check_sgd_stream_links(str(sgd), set(), set())
                    self.assertFalse(ok, f"missing {ext} stream must fail")
                    self.assertIn(target, msg)

                    ok, msg = va.check_sgd_stream_links(str(sgd), {f"clip{ext}"}, {target})
                    self.assertTrue(ok, msg)
                    self.assertEqual(msg, "OK (verified 1 stream references)")

    def test_sgd_reports_ambiguous_matches_alongside_missing_links(self) -> None:
        """When an SGD has both missing and ambiguous stream links, callers need both diagnostics."""
        with tempfile.TemporaryDirectory() as tmp:
            sgd = Path(tmp) / "mixed.sgd"
            sgd.write_bytes(b"SYNTHETIC\0missing/gone.at3\0other/jingle.at3\0")

            ok, msg = va.check_sgd_stream_links(str(sgd), {"jingle.at3"}, set())
            self.assertFalse(ok)
            self.assertIn("Missing target stream files: missing/gone.at3", msg)
            self.assertIn("ambiguous basename matches (kept): other/jingle.at3", msg)

    def test_uppercase_sgd_and_uppercase_stream_filename_are_resolved_case_insensitively(self) -> None:
        """Uppercase .SGD assets must be link-checked, and uppercase stream filenames must match case-insensitively."""
        archive = _clean_tree(self.tree)
        _write_bytes(archive / "audio" / "CLIP.AT3", b"synthetic clip bytes")
        (archive / "VOICE.SGD").write_bytes(b"SYNTHETIC\0missing/gone.at3\0")
        inv = json.loads((archive / "inventory_map.json").read_text(encoding="utf-8"))
        inv["sounds"].append({"name": "VOICE.SGD", "path": "VOICE.SGD", "size_bytes": 26})
        _write_json(archive / "inventory_map.json", inv)
        _write_reference(self.ref, {})

        proc_missing = _run_validator(self.tree, self.ref)
        self.assertEqual(proc_missing.returncode, 1, _combined(proc_missing))
        self.assertIn("Missing Sound Streams / Broken links", _combined(proc_missing))
        self.assertIn("missing/gone.at3", _combined(proc_missing))

        # Now reference CLIP.AT3 via a different folder path so resolution depends
        # on local_files_lower having lowercased the on-disk uppercase filename.
        (archive / "VOICE.SGD").write_bytes(b"SYNTHETIC\0other/clip.at3\0")
        proc_match = _run_validator(self.tree, self.ref)
        self.assertEqual(proc_match.returncode, 0, _combined(proc_match))
        self.assertEqual(_count(_combined(proc_match), "Sound link failures"), 0)


class CleanControlTests(ValidatorCliBase):
    def test_clean_tree_bootstraps_and_revalidates_with_exit_zero(self) -> None:
        _clean_tree(self.tree)
        ref = self.base / "bootstrapped_hashes.json"

        proc = _run_validator(self.tree, ref, "--bootstrap")
        self.assertEqual(proc.returncode, 0, _combined(proc))
        self.assertIn("Verification SUCCESS", _combined(proc))
        self.assertTrue(ref.is_file())
        digests = json.loads(ref.read_text(encoding="utf-8"))["digests"]
        self.assertEqual(len(digests), 3)  # tex.gim, bgm.sgd, music/jingle.at3
        self.assertIn("archive_a/tex.gim", digests)

        # A re-run against the freshly bootstrapped manifest must stay clean.
        proc = _run_validator(self.tree, ref)
        self.assertEqual(proc.returncode, 0, _combined(proc))
        self.assertIn("Verification SUCCESS", _combined(proc))
        self.assertEqual(_count(_combined(proc), "Inventories parsed"), 1)
        self.assertEqual(_count(_combined(proc), "Hash mismatches"), 0)

    def test_empty_reference_is_a_warning_not_a_failure_without_strict(self) -> None:
        _clean_tree(self.tree)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 0, _combined(proc))
        out = _combined(proc)
        self.assertIn("missing from golden reference hashes", out)
        self.assertIn("Verification SUCCESS", out)

    def test_strict_mode_fails_when_assets_are_missing_from_golden_reference(self) -> None:
        """Under --strict, any extracted asset absent from the golden manifest must fail the run."""
        _clean_tree(self.tree)
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref, "--strict")

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("--strict set: treating missing-from-golden as failure", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Verification SUCCESS", out)


class GoldenHashTests(ValidatorCliBase):
    def test_corrupted_asset_against_golden_reference_fails(self) -> None:
        archive = _clean_tree(self.tree)
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)

        # Flip one byte of the texture after bootstrapping.
        data = bytearray((archive / "tex.gim").read_bytes())
        data[-1] ^= 0xFF
        (archive / "tex.gim").write_bytes(bytes(data))

        proc = _run_validator(self.tree, ref)
        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Hash Corruptions / Mismatches", out)
        self.assertIn("Hash mismatch", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_asset_declared_but_missing_on_disk_fails(self) -> None:
        archive = _clean_tree(self.tree)
        (archive / "tex.gim").unlink()
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        self.assertIn("File missing on disk", _combined(proc))

    def test_reference_entry_no_inventory_lists_any_more_fails(self) -> None:
        # The asset leaves the disk and its inventory together, so no listed item
        # looks it up; the reference key alone still names it.
        archive = _clean_tree(self.tree)
        _write_bytes(archive / "data.bin", b"synthetic data")
        inv = json.loads((archive / "inventory_map.json").read_text(encoding="utf-8"))
        inv["other"].append({"name": "data.bin", "path": "data.bin", "size_bytes": 14})
        _write_json(archive / "inventory_map.json", inv)
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)

        (archive / "data.bin").unlink()
        inv["other"] = []
        _write_json(archive / "inventory_map.json", inv)
        proc = _run_validator(self.tree, ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertEqual(_count(out, "Missing from tree"), 1)
        self.assertIn("archive_a/data.bin", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_a_whole_inventory_that_disappeared_fails(self) -> None:
        _clean_tree(self.tree)
        second = self.tree / "archive_b"
        _write_bytes(second / "data.bin", b"synthetic data")
        _write_inventory(self.tree, "archive_b", inv=_producer_inventory(
            textures=[], sounds=[], other=[{"name": "data.bin", "path": "data.bin", "size_bytes": 14}],
        ))
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)

        (second / "data.bin").unlink()
        (second / "inventory_map.json").unlink()
        second.rmdir()
        proc = _run_validator(self.tree, ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertEqual(_count(out, "Missing from tree"), 1)
        self.assertIn("archive_b/data.bin", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_a_listed_asset_missing_on_disk_is_reported_once(self) -> None:
        archive = _clean_tree(self.tree)
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)
        (archive / "tex.gim").unlink()
        proc = _run_validator(self.tree, ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("File missing on disk", out)
        # Still listed by its inventory, so it is a mismatch, not also missing from tree.
        self.assertEqual(_count(out, "Missing from tree"), 0)


    def test_a_failed_inventory_does_not_report_its_assets_missing_from_tree(self) -> None:
        # The assets are still on disk and still listed; only the inventory failed
        # to load.  The failure is the cause, and its keys were not examined.
        archive = _clean_tree(self.tree)
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)
        (archive / "inventory_map.json").write_bytes(b"{not json at all")
        proc = _run_validator(self.tree, ref)

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertEqual(_count(out, "Inventories failed"), 1)
        self.assertIn("Inventory Index Failures", out)
        self.assertEqual(_count(out, "Missing from tree"), 0)
        self.assertNotIn("missing from tree)", out)
        self.assertEqual(_count(out, "Not examined"), 3)
        self.assertNotIn("Verification SUCCESS", out)

    def test_failed_inventory_prefix_does_not_mask_sibling_archive_missing_from_tree(self) -> None:
        """A failed archive_a inventory must not mask missing assets under sibling archive_a2."""
        archive_a = _clean_tree(self.tree)
        sibling = self.tree / "archive_a2"
        _write_bytes(sibling / "data.bin", b"synthetic sibling data")
        _write_inventory(
            self.tree,
            "archive_a2",
            inv=_producer_inventory(
                textures=[],
                sounds=[],
                other=[{"name": "data.bin", "path": "data.bin", "size_bytes": 22}],
            ),
        )
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)

        # Fail archive_a's inventory and drop archive_a2/data.bin from its inventory and disk.
        (archive_a / "inventory_map.json").write_bytes(b"{not json")
        (sibling / "data.bin").unlink()
        _write_inventory(
            self.tree,
            "archive_a2",
            inv=_producer_inventory(textures=[], sounds=[], other=[]),
        )

        proc = _run_validator(self.tree, ref)
        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertEqual(_count(out, "Not examined"), 3)
        self.assertEqual(_count(out, "Missing from tree"), 1)
        self.assertIn("archive_a2/data.bin", out)

    def test_unreadable_listed_asset_fails_closed_without_traceback(self) -> None:
        """An unreadable listed asset must be reported as a failure without a traceback or host path leak."""
        archive = _clean_tree(self.tree)
        tex_path = archive / "tex.gim"
        undo = _make_unreadable(tex_path)
        if undo is None:
            self.skipTest("host cannot produce an unreadable file without privileges")
        try:
            _write_reference(self.ref, {})
            proc = _run_validator(self.tree, self.ref)
        finally:
            undo()

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Unreadable asset:", out)
        self.assertIn("Verification FAILED", out)
        self.assertNotIn("Traceback", out)
        self.assertNotIn(str(tex_path), out)

class BootstrapIntegrityTests(ValidatorCliBase):
    def test_bootstrap_with_a_bad_inventory_fails_and_writes_no_manifest(self) -> None:
        _clean_tree(self.tree)
        _write_inventory(self.tree, "archive_bad", raw=b"{ truncated")
        ref = self.base / "bootstrapped_hashes.json"

        proc = _run_validator(self.tree, ref, "--bootstrap")

        self.assertEqual(proc.returncode, 1, _combined(proc))
        self.assertFalse(ref.exists(), "a manifest must never be written from an incompletely examined tree")
        self.assertIn("Verification FAILED", _combined(proc))

    def test_bootstrap_with_a_missing_listed_asset_keeps_the_previous_manifest(self) -> None:
        archive = _clean_tree(self.tree)
        ref = self.base / "bootstrapped_hashes.json"
        self.assertEqual(_run_validator(self.tree, ref, "--bootstrap").returncode, 0)
        previous = ref.read_bytes()

        (archive / "tex.gim").unlink()
        proc = _run_validator(self.tree, ref, "--bootstrap")

        self.assertEqual(proc.returncode, 1, _combined(proc))
        out = _combined(proc)
        self.assertIn("Refusing to bootstrap", out)
        self.assertIn("File missing on disk", out)
        self.assertEqual(ref.read_bytes(), previous, "an incomplete manifest must not replace the previous one")


# ---------------------------------------------------------------------------
# Unit-level checks of the schema validator and the GIM parser
# ---------------------------------------------------------------------------


class InventoryShapeTests(unittest.TestCase):
    def test_producer_shape_validates_cleanly(self) -> None:
        self.assertEqual(va.validate_inventory_shape(_producer_inventory()), [])

    def test_pre_rejected_extractor_shape_still_validates(self) -> None:
        inv = _producer_inventory()
        del inv["rejected"]
        self.assertEqual(va.validate_inventory_shape(inv), [])

    def test_missing_and_mistyped_categories_are_reported(self) -> None:
        problems = va.validate_inventory_shape({"textures": []})
        self.assertTrue(any("missing required category 'sounds'" in p for p in problems))

        problems = va.validate_inventory_shape(_producer_inventory(textures={"a": 1}))
        self.assertTrue(any("category 'textures' must be a list" in p for p in problems))

        problems = va.validate_inventory_shape(_producer_inventory(rejected={"a": 1}))
        self.assertTrue(any("category 'rejected' must be a list" in p for p in problems))

    def test_item_shape_matrix(self) -> None:
        cases = {
            "not an object": ["plain string"],
            "missing name": [{"path": "a.bin", "size_bytes": 1}],
            "missing path": [{"name": "a.bin", "size_bytes": 1}],
            "missing size": [{"name": "a.bin", "path": "a.bin"}],
            "empty name": [{"name": "", "path": "a.bin", "size_bytes": 1}],
            "empty path": [{"name": "a.bin", "path": "", "size_bytes": 1}],
            "negative size": [{"name": "a.bin", "path": "a.bin", "size_bytes": -1}],
            "string size": [{"name": "a.bin", "path": "a.bin", "size_bytes": "1"}],
            "boolean size": [{"name": "a.bin", "path": "a.bin", "size_bytes": True}],
            "escaping path": [{"name": "a.bin", "path": "../a.bin", "size_bytes": 1}],
            "absolute path": [{"name": "a.bin", "path": "/etc/a.bin", "size_bytes": 1}],
            "drive path": [{"name": "a.bin", "path": "C:" + chr(92) + "a.bin", "size_bytes": 1}],
        }
        for label, items in cases.items():
            with self.subTest(case=label):
                problems = va.validate_inventory_shape(_producer_inventory(other=items))
                self.assertTrue(problems, f"{label} must be rejected")

    def test_rejected_items_require_a_string_reason(self) -> None:
        problems = va.validate_inventory_shape(_producer_inventory(rejected=[{"name": "x"}]))
        self.assertTrue(any("rejected[0]" in p for p in problems))

    def test_extra_item_keys_are_tolerated(self) -> None:
        items = [{"name": "tex.gim", "path": "tex.gim", "size_bytes": 4, "png_path": "tex.png"}]
        self.assertEqual(va.validate_inventory_shape(_producer_inventory(textures=items)), [])

    def test_backslash_escapes_non_string_name_and_zero_size(self) -> None:
        """Inventory schema validation must block backslash path escapes and non-string names, while allowing 0-byte files."""
        bad_cases = {
            "leading backslash": [{"name": "a.bin", "path": "\\a.bin", "size_bytes": 1}],
            "backslash parent traversal": [{"name": "a.bin", "path": "sub\\..\\a.bin", "size_bytes": 1}],
            "non-string truthy name": [{"name": 123, "path": "a.bin", "size_bytes": 1}],
        }
        for label, items in bad_cases.items():
            with self.subTest(case=label):
                problems = va.validate_inventory_shape(_producer_inventory(other=items))
                self.assertTrue(problems, f"{label} must be rejected")

        zero_byte = [{"name": "empty.bin", "path": "empty.bin", "size_bytes": 0}]
        self.assertEqual(va.validate_inventory_shape(_producer_inventory(other=zero_byte)), [])


class GimPaletteUnitTests(unittest.TestCase):
    def test_gim_scanner_constants_match_the_extractor(self) -> None:
        extract_script = SCRIPT.with_name("extract_xb.py")
        spec = importlib.util.spec_from_file_location(
            "extract_xb_constants_under_test", extract_script
        )
        assert spec is not None and spec.loader is not None
        decoder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(decoder)

        self.assertEqual(va.GIM_MAGIC, decoder.GIM_MAGIC)
        self.assertEqual(va.GIM_HEADER_SIZE, decoder.GIM_HEADER_SIZE)
        self.assertEqual(va.GIM_BLOCK_HEADER_SIZE, decoder.GIM_BLOCK_HEADER_SIZE)
        self.assertEqual(va.GIM_CONTENT_HEADER_SIZE, decoder.GIM_CONTENT_HEADER_SIZE)
        self.assertEqual(va.GIM_SUPPORTED_IMAGE_FORMATS, decoder.GIM_SUPPORTED_IMAGE_FORMATS)
        self.assertEqual(va.GIM_MAX_SCAN_DEPTH, decoder.GIM_MAX_NESTING)
        self.assertEqual(va.GIM_MAX_BLOCKS, decoder.GIM_MAX_BLOCKS)

    def test_valid_t8_fixture_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "ok.gim"
            path.write_bytes(VALID_T8_GIM)
            ok, msg = va.check_gim_palette(str(path))
            self.assertTrue(ok, msg)
            self.assertIn("Valid T8 palette", msg)

    def test_short_or_missing_header_is_a_failure_with_diagnostic(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            empty = Path(tmp) / "empty.gim"
            empty.write_bytes(b"")
            ok, msg = va.check_gim_palette(str(empty))
            self.assertFalse(ok)
            self.assertIn("Truncated GIM header", msg)

            short = Path(tmp) / "short.gim"
            short.write_bytes(b"MIG.00.1PSP")
            ok, msg = va.check_gim_palette(str(short))
            self.assertFalse(ok)
            self.assertIn("Truncated GIM header", msg)

    def test_wrong_magic_is_a_failure(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "wrong.gim"
            path.write_bytes(b"XIG.00.1PSP" + b"\0" * 45)
            ok, msg = va.check_gim_palette(str(path))
            self.assertFalse(ok)
            self.assertIn("Invalid GIM header magic", msg)

    def test_unreadable_file_is_a_failure(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad_path = Path(tmp) / "does_not_exist.gim"
            ok, msg = va.check_gim_palette(str(bad_path))
            self.assertFalse(ok)
            self.assertIn("Failed to read file", msg)
            # str(OSError) repr-escapes the path on Windows (doubled backslashes), so a plain
            # str(bad_path) check cannot see that leak. The file name shows in both forms.
            self.assertNotIn(bad_path.name, msg)
            self.assertNotIn(str(bad_path).replace("\\", "\\\\"), msg)

    def test_hostile_block_headers_fail_with_block_context(self) -> None:
        cases = {
            "zero block size": _gim(_block(0x0004, b"", size=0)),
            "block below header size": _gim(_block(0x0004, b"", size=8)),
            "block past end of data": _gim(_block(0x0004, b"", size=48)),
            "body too short for a block header": b"MIG.00.1PSP" + b"\0" * 5 + b"\x04\0",
            "header size zero": _gim(_block(0x0004, b"abcd", header_size=0)),
            "header size above block": _gim(_block(0x0004, b"abcd", header_size=64)),
            "field read past end": _gim(_block(0x0004, b"")),
        }
        for label, blob in cases.items():
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "bad.gim"
                    path.write_bytes(blob)
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertFalse(ok, f"{label} must fail")
                    self.assertTrue(
                        "Corrupted GIM block structure" in msg or "Truncated GIM" in msg,
                        msg,
                    )
                    self.assertNotIn("Traceback", msg)

    def test_palette_bounds_are_block_content_relative(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            past_end = Path(tmp) / "past.gim"
            # p_end=50 is numerically below the palette block's absolute end
            # (file offset 16 + 56 = 72), which is exactly the coordinate
            # confusion the old absolute-bound check allowed; it must be read
            # relative to the block content region (40 bytes).
            past_end.write_bytes(_gim(_image_block(fmt=5), _palette_block(start=36, end=50)))
            ok, msg = va.check_gim_palette(str(past_end))
            self.assertFalse(ok)
            self.assertIn("extends past its block's content region", msg)

            inverted = Path(tmp) / "inverted.gim"
            inverted.write_bytes(_gim(_image_block(fmt=5), _palette_block(start=40, end=36)))
            ok, msg = va.check_gim_palette(str(inverted))
            self.assertFalse(ok)
            self.assertIn("inverted", msg)

    def test_gim_without_an_image_block_is_rejected(self) -> None:
        cases = {
            "palette only": _gim(_palette_block()),
            "container with palette only": _gim(_block(0x0002, _palette_block())),
            "unknown block only": _gim(_block(0x00FF, b"\0" * 40)),
            "no blocks at all": b"MIG.00.1PSP" + b"\0" * 5,
        }
        for label, blob in cases.items():
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "noimage.gim"
                    path.write_bytes(blob)
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertFalse(ok, f"{label} must fail")
                    self.assertIn("No image block (0x0004) found", msg)

    def test_unsupported_image_format_is_rejected(self) -> None:
        # decode_gim_data only decodes formats 0-5; anything else must not pass
        # as a successful direct-color check.
        for fmt in (6, 7, 255):
            with self.subTest(fmt=fmt):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "fmt.gim"
                    path.write_bytes(_gim(_image_block(fmt=fmt)))
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertFalse(ok)
                    self.assertIn(f"Unsupported GIM image format {fmt}", msg)

    def test_clean_direct_color_controls_pass(self) -> None:
        for fmt in (0, 1, 2, 3):
            with self.subTest(fmt=fmt):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "direct.gim"
                    path.write_bytes(_gim(_image_block(fmt=fmt)))
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertTrue(ok, msg)
                    self.assertIn(f"Direct color format ({fmt})", msg)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nopal.gim"
            path.write_bytes(_gim(_image_block(fmt=4)))
            ok, msg = va.check_gim_palette(str(path))
            self.assertFalse(ok)
            self.assertIn("requires a palette", msg)

            empty_pal = Path(tmp) / "emptypal.gim"
            empty_pal.write_bytes(_gim(_image_block(fmt=5), _palette_block(raw=b"", start=36, end=36)))
            ok, msg = va.check_gim_palette(str(empty_pal))
            self.assertFalse(ok)
            self.assertIn("0-byte", msg)

    def test_nested_container_blocks_are_scanned(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nested.gim"
            path.write_bytes(_gim(_block(0x0002, _image_block(fmt=5) + _palette_block())))
            ok, msg = va.check_gim_palette(str(path))
            self.assertTrue(ok, msg)
            self.assertIn("Valid T8 palette", msg)

    def test_decoder_nesting_boundary_is_exact(self) -> None:
        # decode_gim_data rejects only when depth > GIM_MAX_NESTING (32), so
        # the validator must accept 32 container levels and reject 33: a lower
        # limit here would reject GIMs the production decoder accepts.
        for levels, expect_ok in ((32, True), (33, False)):
            with self.subTest(levels=levels, expect_ok=expect_ok):
                nested = _image_block(fmt=0)
                for _ in range(levels):
                    nested = _block(0x0002, nested)
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "deep.gim"
                    path.write_bytes(_gim(nested))
                    ok, msg = va.check_gim_palette(str(path))
                    if expect_ok:
                        self.assertTrue(ok, f"32 levels must pass: {msg}")
                        self.assertIn("Direct color format (0)", msg)
                    else:
                        self.assertFalse(ok)
                        self.assertIn("nesting deeper than 32", msg)

    def test_deep_nesting_is_bounded(self) -> None:
        nested = _image_block(fmt=0)
        for _ in range(40):
            nested = _block(0x0002, nested)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "deep.gim"
            path.write_bytes(_gim(nested))
            ok, msg = va.check_gim_palette(str(path))
            self.assertFalse(ok)
            self.assertIn("nesting deeper", msg)

    def test_undersized_content_header_cannot_read_into_the_next_block(self) -> None:
        # The declared block size bounds the content region, not the bytes that
        # happen to follow in the file: a 48-byte image block with a 16-byte
        # header leaves a 32-byte content region, and the format field must not
        # be served from the following bytes.
        for block_id, label in ((0x0004, "image"), (0x0005, "palette")):
            with self.subTest(block=label):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "undersized.gim"
                    path.write_bytes(_gim(_block(block_id, b"\0" * 8, size=48), b"\0" * 40))
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertFalse(ok, f"undersized {label} content header must fail")
                    self.assertIn("content region is 32 bytes", msg)

    def test_truncated_trailing_block_bytes_are_rejected(self) -> None:
        # 1-15 trailing bytes after an otherwise valid GIM are a truncated
        # block header, not ignorable padding.
        for n in range(1, 16):
            with self.subTest(trailing_bytes=n):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "trailing.gim"
                    path.write_bytes(VALID_T8_GIM + b"\xff" * n)
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertFalse(ok, f"{n} trailing byte(s) must fail")
                    self.assertIn("truncated block header", msg)

    def test_gim_magic_checks_all_eleven_bytes(self) -> None:
        """A GIM header whose 11th magic byte is corrupted must be rejected as invalid magic."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad_last_magic.gim"
            path.write_bytes(b"MIG.00.1PSX" + b"\0" * 5 + _image_block(fmt=0))
            ok, msg = va.check_gim_palette(str(path))
            self.assertFalse(ok)
            self.assertIn("Invalid GIM header magic", msg)

    def test_gim_block_count_cap_enforced(self) -> None:
        """GIM scanning must stop when a file declares more blocks than GIM_MAX_BLOCKS."""
        two_blocks = _gim(_block(0x00FF, b""), _image_block(fmt=0))
        three_blocks = _gim(_block(0x00FF, b""), _block(0x00FF, b""), _image_block(fmt=0))
        with mock.patch.object(va, "GIM_MAX_BLOCKS", 2):
            with tempfile.TemporaryDirectory() as tmp:
                ok_path = Path(tmp) / "two.gim"
                ok_path.write_bytes(two_blocks)
                ok, msg = va.check_gim_palette(str(ok_path))
                self.assertTrue(ok, msg)

                too_many = Path(tmp) / "three.gim"
                too_many.write_bytes(three_blocks)
                ok, msg = va.check_gim_palette(str(too_many))
                self.assertFalse(ok)
                self.assertIn("more than 2 blocks", msg)

    def test_empty_16_byte_auxiliary_block_and_exact_content_header_pass(self) -> None:
        """A 16-byte header-only auxiliary block and an exact 36-byte image content header are structurally valid."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "minimal.gim"
            path.write_bytes(_gim(_block(0x00FF, b""), _image_block(fmt=0, raw=b"")))
            ok, msg = va.check_gim_palette(str(path))
            self.assertTrue(ok, msg)
            self.assertIn("Direct color format (0)", msg)

    def test_non_image_block_with_header_size_above_block_size_fails(self) -> None:
        """Any block declaring hdr_size > block_size is malformed, even when it is not an image or palette block."""
        for block_id in (0x00FF, 0x0002):
            with self.subTest(block_id=hex(block_id)):
                with tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / "bad_hdr.gim"
                    path.write_bytes(_gim(_block(block_id, b"abcd", header_size=64), _image_block(fmt=0)))
                    ok, msg = va.check_gim_palette(str(path))
                    self.assertFalse(ok)
                    self.assertIn("invalid header size 64", msg)

    def test_image_data_bounds_and_offending_block_context(self) -> None:
        """Image block data offsets must be non-inverted and inside the block content region, with block ID and offset reported."""
        def _custom_image_block(d_off: int, d_end: int) -> bytes:
            content = bytearray(36)
            struct.pack_into("<H", content, 4, 0)
            struct.pack_into("<I", content, 28, d_off)
            struct.pack_into("<I", content, 32, d_end)
            return _block(0x0004, bytes(content) + b"\x00\x01\x02\x03")

        with tempfile.TemporaryDirectory() as tmp:
            inverted = Path(tmp) / "img_inverted.gim"
            inverted.write_bytes(_gim(_custom_image_block(40, 36)))
            ok, msg = va.check_gim_palette(str(inverted))
            self.assertFalse(ok)
            self.assertIn("image data offsets inverted", msg)
            self.assertIn("(in 0x0004 block at offset 0x10)", msg)

            past_end = Path(tmp) / "img_past_end.gim"
            past_end.write_bytes(_gim(_custom_image_block(36, 50)))
            ok, msg = va.check_gim_palette(str(past_end))
            self.assertFalse(ok)
            self.assertIn("extends past its block's content region", msg)
            self.assertIn("(in 0x0004 block at offset 0x10)", msg)

    def test_picture_container_block_0x0003_is_scanned(self) -> None:
        """GIM picture container blocks (0x0003) must be traversed to find nested image and palette blocks."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "pic_container.gim"
            path.write_bytes(_gim(_block(0x0003, _image_block(fmt=5) + _palette_block())))
            ok, msg = va.check_gim_palette(str(path))
            self.assertTrue(ok, msg)
            self.assertIn("Valid T8 palette", msg)

    def test_valid_t4_indexed_gim_passes_and_reports_t4(self) -> None:
        """A valid T4 indexed texture with a non-empty palette must pass and identify itself as T4."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "ok_t4.gim"
            path.write_bytes(_gim(_image_block(fmt=4), _palette_block()))
            ok, msg = va.check_gim_palette(str(path))
            self.assertTrue(ok, msg)
            self.assertIn("Valid T4 palette", msg)


class ReferenceFormatTests(ValidatorCliBase):
    """Golden reference formats (issue #969).

    Legacy unversioned MD5 references keep validating and print one regenerate
    note. New references are written as versioned SHA-256. An unknown algorithm
    or a malformed digest fails closed.
    """

    def test_legacy_md5_reference_still_validates(self) -> None:
        _clean_tree(self.tree)
        _write_json(self.ref, _legacy_reference(self.tree))
        proc = _run_validator(self.tree, self.ref)
        out = _combined(proc)

        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("Verification SUCCESS", out)
        self.assertEqual(_count(out, "Hash mismatches"), 0)
        self.assertEqual(_count(out, "Missing from golden"), 0)

    def test_legacy_reference_prints_one_regenerate_note_without_failing(self) -> None:
        _clean_tree(self.tree)
        _write_json(self.ref, _legacy_reference(self.tree))
        proc = _run_validator(self.tree, self.ref)
        out = _combined(proc)

        self.assertEqual(proc.returncode, 0, out)
        notes = [line for line in out.splitlines() if "legacy unversioned MD5" in line]
        self.assertEqual(len(notes), 1, out)
        self.assertIn("--bootstrap", notes[0])

    def test_versioned_sha256_reference_validates_without_legacy_note(self) -> None:
        _clean_tree(self.tree)
        _write_json(self.ref, _versioned_reference(self.tree))
        proc = _run_validator(self.tree, self.ref)
        out = _combined(proc)

        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("Verification SUCCESS", out)
        self.assertEqual(_count(out, "Hash mismatches"), 0)
        # A missing entry is only a warning, so require every file to match a reference entry.
        self.assertEqual(_count(out, "Missing from golden"), 0)
        self.assertNotIn("legacy unversioned MD5", out)

    def test_legacy_md5_mismatch_is_reported(self) -> None:
        self._assert_mismatch_reported(_legacy_reference, _md5_hex)

    def test_sha256_mismatch_is_reported(self) -> None:
        self._assert_mismatch_reported(_versioned_reference, _sha256_hex)

    def _assert_mismatch_reported(self, make_reference, digest) -> None:
        archive = _clean_tree(self.tree)
        # Reference is built from the untouched tree, then one byte is flipped.
        _write_json(self.ref, make_reference(self.tree))
        data = bytearray((archive / "tex.gim").read_bytes())
        data[-1] ^= 0xFF
        (archive / "tex.gim").write_bytes(bytes(data))

        proc = _run_validator(self.tree, self.ref)
        out = _combined(proc)
        self.assertEqual(proc.returncode, 1, out)
        self.assertIn("Hash Corruptions / Mismatches", out)
        self.assertIn("archive_a/tex.gim: Hash mismatch", out)
        # The digest actually compared is the one the reference format declares.
        self.assertIn(f"Got: {digest(bytes(data))}", out)
        self.assertNotIn("Verification SUCCESS", out)

    def test_newly_written_reference_uses_versioned_sha256(self) -> None:
        _clean_tree(self.tree)
        ref = self.base / "bootstrapped_hashes.json"
        proc = _run_validator(self.tree, ref, "--bootstrap")
        self.assertEqual(proc.returncode, 0, _combined(proc))

        payload = json.loads(ref.read_text(encoding="utf-8"))
        self.assertEqual(payload, _versioned_reference(self.tree))

        proc = _run_validator(self.tree, ref)
        out = _combined(proc)
        self.assertEqual(proc.returncode, 0, out)
        self.assertNotIn("legacy unversioned MD5", out)

    def test_unknown_digest_algorithm_fails_closed(self) -> None:
        _clean_tree(self.tree)
        digests = _reference_digests(self.tree, _sha256_hex)
        for algorithm in ("sha1", "blake2b", "SHA256"):
            with self.subTest(algorithm=algorithm):
                _write_json(self.ref, {
                    "format_version": 1,
                    "algorithm": algorithm,
                    "digests": digests,
                })
                proc = _run_validator(self.tree, self.ref)
                out = _combined(proc)
                self.assertEqual(proc.returncode, 1, out)
                self.assertIn("Error reading reference hashes", out)
                self.assertIn("unsupported digest algorithm", out)
                self.assertNotIn("Verification SUCCESS", out)

    def test_malformed_reference_fails_closed(self) -> None:
        _clean_tree(self.tree)
        key = "archive_a/tex.gim"
        good = _reference_digests(self.tree, _sha256_hex)

        def versioned(**overrides) -> dict:
            payload = {"format_version": 1, "algorithm": "sha256", "digests": dict(good)}
            payload.update(overrides)
            return payload

        cases = {
            "truncated sha256 digest": versioned(digests={key: good[key][:20]}),
            "non-hex sha256 digest": versioned(digests={key: "g" * 64}),
            "md5-length digest under sha256": versioned(digests={key: "0" * 32}),
            "non-string digest": versioned(digests={key: 1234}),
            "digests not an object": versioned(digests=[key]),
            "digests missing": {"format_version": 1, "algorithm": "sha256"},
            "unknown format_version": versioned(format_version=2),
            "unexpected top-level key": versioned(extra="x"),
            "malformed legacy md5 digest": {key: "not-a-digest"},
            "top-level list": [key],
        }
        for label, payload in cases.items():
            with self.subTest(case=label):
                _write_json(self.ref, payload)
                proc = _run_validator(self.tree, self.ref)
                out = _combined(proc)
                self.assertEqual(proc.returncode, 1, out)
                self.assertIn("Error reading reference hashes", out)
                self.assertNotIn("Verification SUCCESS", out)

    def test_compute_digest_hashes_entire_multi_chunk_file(self) -> None:
        """Files larger than the 64 KiB read chunk must be hashed in full, not only their first chunk."""
        data = (b"A" * 65536) + b"tail-bytes-beyond-first-chunk"
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "large.bin"
            path.write_bytes(data)
            self.assertEqual(va.compute_digest(str(path), "sha256"), _sha256_hex(data))
            self.assertEqual(va.compute_digest(str(path), "md5"), _md5_hex(data))

    def test_boolean_format_version_and_overlong_digests_fail_closed(self) -> None:
        """Boolean format_version (True == 1 in Python) and digests with trailing characters must be rejected."""
        key = "archive_a/tex.gim"
        good_sha = _sha256_hex(b"synthetic")
        good_md5 = _md5_hex(b"synthetic")
        cases = {
            "boolean format_version": {
                "format_version": True,
                "algorithm": "sha256",
                "digests": {key: good_sha},
            },
            "overlong sha256 digest": {
                "format_version": 1,
                "algorithm": "sha256",
                "digests": {key: good_sha + "00"},
            },
            "overlong legacy md5 digest": {key: good_md5 + "00"},
        }
        for label, payload in cases.items():
            with self.subTest(case=label):
                with self.assertRaises(va.ReferenceFormatError):
                    va.parse_reference(payload)


class ExitCodeContractTests(ValidatorCliBase):
    def test_missing_target_directory_exits_nonzero(self) -> None:
        proc = _run_validator(self.base / "does_not_exist", self.ref)
        self.assertEqual(proc.returncode, 1)
        self.assertIn("Target directory does not exist", _combined(proc))

    def test_tree_without_inventories_exits_nonzero(self) -> None:
        _write_bytes(self.tree / "loose.bin", b"synthetic")
        _write_reference(self.ref, {})
        proc = _run_validator(self.tree, self.ref)
        self.assertEqual(proc.returncode, 1)
        self.assertIn("No inventory_map.json indices found", _combined(proc))

    def test_missing_reference_without_bootstrap_exits_two(self) -> None:
        _clean_tree(self.tree)
        proc = _run_validator(self.tree, self.base / "absent.json")
        self.assertEqual(proc.returncode, 2)
        self.assertIn("not found", _combined(proc))


if __name__ == "__main__":
    unittest.main()
