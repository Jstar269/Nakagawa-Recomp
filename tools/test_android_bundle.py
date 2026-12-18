# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the single-file Android export format (<DISC>.nkandroid, #4212)."""

from __future__ import annotations

import hashlib
import io
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import nk_cli  # noqa: E402


GOLDEN_DISC_ID = "ULUS10390"
GOLDEN_COMPLETION = b'{"status":"complete"}\n'
GOLDEN_IDENTITY = b'{"disc":{"id":"ULUS10390"}}\n'
GOLDEN_HEX = (
    "4e4b414e44504b000100000002000000554c5553313033393000000000000000"
    "b9000000000000003b0100000000000096c420e29f551a06e2828ae644eb73c4"
    "3c51b306c946bac2dd97f1d5338849342b007061636b616765732f554c555331"
    "303339302f636f6d706c6574696f6e2d6d616e69666573742e6a736f6e160000"
    "0000000000d12df96e8d922d035ca400abb39171428d8596f829f9bad5d707ef"
    "1c145e372c3a007469746c652d696e7075742d6964656e7469746965732f554c"
    "555331303339302f7469746c652d696e7075742d6964656e746974792e6a736f"
    "6e1c00000000000000585d199da380bf812ed6fb89330f962c218cc98d971451"
    "a935ccd0ad925314307b22737461747573223a22636f6d706c657465227d0a7b"
    "2264697363223a7b226964223a22554c55533130333930227d7d0a"
)


def _independent_read_bundle(raw: bytes) -> tuple[str, dict[str, bytes]]:
    """Small independent v1 reader used only by tests to verify the writer's output."""
    if len(raw) < 80:
        raise ValueError("short header")
    magic = raw[0:8]
    if magic != b"NKANDPK\x00":
        raise ValueError(f"bad magic: {magic!r}")
    version, entry_count = struct.unpack_from("<II", raw, 8)
    if version != 1:
        raise ValueError(f"bad version: {version}")
    if not (1 <= entry_count <= 16384):
        raise ValueError(f"bad entry_count: {entry_count}")
    disc_raw = raw[16:32]
    if disc_raw[9:] != b"\x00" * 7:
        raise ValueError("non-zero disc padding")
    disc_id = disc_raw[:9].decode("ascii")
    table_bytes, total_bytes = struct.unpack_from("<QQ", raw, 32)
    table_sha = raw[48:80]
    if total_bytes != len(raw):
        raise ValueError(f"total_bytes {total_bytes} != file size {len(raw)}")
    if 80 + table_bytes > len(raw):
        raise ValueError("table out of bounds")
    table = raw[80:80 + table_bytes]
    if hashlib.sha256(table).digest() != table_sha:
        raise ValueError("table sha256 mismatch")

    pos = 0
    records: list[tuple[str, int, bytes]] = []
    prev_name: bytes | None = None
    for _ in range(entry_count):
        if pos + 2 > len(table):
            raise ValueError("truncated table record")
        (name_len,) = struct.unpack_from("<H", table, pos)
        pos += 2
        if not (1 <= name_len <= 200) or pos + name_len + 40 > len(table):
            raise ValueError("invalid table record length")
        name_bytes = table[pos:pos + name_len]
        pos += name_len
        if prev_name is not None and not (prev_name < name_bytes):
            raise ValueError("entry names not strictly ascending")
        prev_name = name_bytes
        (size,) = struct.unpack_from("<Q", table, pos)
        pos += 8
        digest = table[pos:pos + 32]
        pos += 32
        records.append((name_bytes.decode("ascii"), size, digest))
    if pos != len(table):
        raise ValueError("trailing table bytes")

    data_pos = 80 + table_bytes
    files: dict[str, bytes] = {}
    for name, size, digest in records:
        if data_pos + size > len(raw):
            raise ValueError("truncated data")
        chunk = raw[data_pos:data_pos + size]
        data_pos += size
        if hashlib.sha256(chunk).digest() != digest:
            raise ValueError(f"digest mismatch for {name}")
        files[name] = chunk
    if data_pos != len(raw):
        raise ValueError("trailing data bytes")
    return disc_id, files


def _write_tree(export_root: Path, disc_id: str, files: dict[str, bytes]) -> None:
    for rel, content in files.items():
        path = export_root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)


class AndroidBundleWriterTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_golden_two_file_bundle(self) -> None:
        export_root = self.root / "golden"
        _write_tree(export_root, GOLDEN_DISC_ID, {
            f"packages/{GOLDEN_DISC_ID}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{GOLDEN_DISC_ID}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        out = nk_cli.write_android_file(export_root, GOLDEN_DISC_ID)
        self.assertEqual(out, export_root / f"{GOLDEN_DISC_ID}.nkandroid")
        raw = out.read_bytes()
        self.assertEqual(raw.hex(), GOLDEN_HEX)
        disc, files = _independent_read_bundle(raw)
        self.assertEqual(disc, GOLDEN_DISC_ID)
        self.assertEqual(files, {
            f"packages/{GOLDEN_DISC_ID}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{GOLDEN_DISC_ID}/title-input-identity.json": GOLDEN_IDENTITY,
        })

    def test_round_trip_multiple_files_including_empty_and_subdir(self) -> None:
        disc = "UCUS98744"
        export_root = self.root / "rt"
        expected = {
            f"packages/{disc}/completion-manifest.json": b'{"status":"complete"}\n',
            f"packages/{disc}/package.json": b'{"schema_version":3}\n',
            f"packages/{disc}/libgame_v1+2=3.so": b"\x7fELF" + bytes(range(64)),
            f"packages/{disc}/modules/empty.prx": b"",
            f"packages/{disc}/modules/sub/guest-mod_1.prx": b"PRXDATA" * 123,
            f"title-input-identities/{disc}/title-input-identity.json": b'{"disc":{"id":"UCUS98744"}}\n',
        }
        _write_tree(export_root, disc, expected)
        out = nk_cli.write_android_file(export_root, disc.lower())
        self.assertEqual(out, export_root / f"{disc}.nkandroid")
        parsed_disc, files = _independent_read_bundle(out.read_bytes())
        self.assertEqual(parsed_disc, disc)
        self.assertEqual(files, expected)

    def test_deterministic_ignoring_mtimes(self) -> None:
        disc = GOLDEN_DISC_ID
        tree_a = self.root / "det_a"
        tree_b = self.root / "det_b"
        content = {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"packages/{disc}/data.bin": b"0123456789abcdef" * 10,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        }
        _write_tree(tree_a, disc, content)
        _write_tree(tree_b, disc, content)
        os.utime(tree_a / f"packages/{disc}/data.bin", (1_600_000_000, 1_600_000_000))
        os.utime(tree_b / f"packages/{disc}/data.bin", (1_700_000_000, 1_700_000_000))
        bytes_a = nk_cli.write_android_file(tree_a, disc).read_bytes()
        bytes_b = nk_cli.write_android_file(tree_b, disc).read_bytes()
        self.assertEqual(bytes_a, bytes_b)

    def test_refuses_symlink(self) -> None:
        disc = GOLDEN_DISC_ID
        export_root = self.root / "sym"
        _write_tree(export_root, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        target = self.root / "outside.bin"
        target.write_bytes(b"secret")
        link = export_root / f"packages/{disc}/linked.bin"
        try:
            os.symlink(target, link)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"host cannot create symlinks: {exc}")
        with self.assertRaises(ValueError):
            nk_cli.write_android_file(export_root, disc)
        self.assertFalse((export_root / f"{disc}.nkandroid").exists())

    def test_refuses_bad_names_and_dotdot(self) -> None:
        disc = GOLDEN_DISC_ID
        bad_rel_paths = [
            ".hidden.json",
            "bad name.bin",
            "a" * 65 + ".bin",
            "a/b/c/d/e/f/g/h/i.bin",  # 9 components
        ]
        for idx, rel in enumerate(bad_rel_paths):
            with self.subTest(rel=rel):
                export_root = self.root / f"bad_{idx}"
                _write_tree(export_root, disc, {
                    f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
                    f"packages/{disc}/{rel}": b"x",
                    f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
                })
                with self.assertRaises(ValueError):
                    nk_cli.write_android_file(export_root, disc)
                self.assertFalse((export_root / f"{disc}.nkandroid").exists())
        # Direct check of the shared name validator for traversal and invalid roots.
        for bad_name in (
            f"packages/{disc}/../other.bin",
            f"packages/{disc}/sub/../x.bin",
            f"/packages/{disc}/completion-manifest.json",
            f"packages\\{disc}\\completion-manifest.json",
            f"other/{disc}/completion-manifest.json",
            "packages/ULUS00001/completion-manifest.json",
        ):
            with self.subTest(bad_name=bad_name):
                self.assertFalse(nk_cli._is_valid_android_file_entry_name(bad_name, disc))

    def test_refuses_missing_required_entries(self) -> None:
        disc = GOLDEN_DISC_ID
        only_pkg = self.root / "no_id"
        _write_tree(only_pkg, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
        })
        with self.assertRaises(ValueError):
            nk_cli.write_android_file(only_pkg, disc)

        only_id = self.root / "no_manifest"
        _write_tree(only_id, disc, {
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        with self.assertRaises(ValueError):
            nk_cli.write_android_file(only_id, disc)

    def test_announce_writes_file_and_falls_back_on_refusal(self) -> None:
        disc = GOLDEN_DISC_ID
        export_root = self.root / "exports" / "android" / disc
        target_dir = export_root / "packages" / disc
        _write_tree(export_root, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        reporter = mock.Mock(is_json_stdout=False)
        stdout = io.StringIO()
        with mock.patch("sys.stdout", stdout):
            nk_cli._announce_android_export(target_dir, reporter)
        self.assertTrue((export_root / f"{disc}.nkandroid").is_file())
        logged = [call.args[0] for call in reporter.log.call_args_list]
        self.assertTrue(any(f"{disc}.nkandroid" in line for line in logged))
        self.assertIn(f"{disc}.nkandroid", stdout.getvalue())

        # Refusal logs ANDROID_FILE_SKIPPED to console and log, and still finishes the folder announcement.
        bad_root = self.root / "bad_user" / "exports" / "android" / disc
        bad_target = bad_root / "packages" / disc
        bad_target.mkdir(parents=True)
        reporter2 = mock.Mock(is_json_stdout=False)
        stdout2 = io.StringIO()
        with mock.patch("sys.stdout", stdout2):
            nk_cli._announce_android_export(bad_target, reporter2)
        logged2 = [call.args[0] for call in reporter2.log.call_args_list]
        self.assertTrue(any(line.startswith("ANDROID_FILE_SKIPPED: ") for line in logged2))
        self.assertIn("ANDROID_FILE_SKIPPED: ", stdout2.getvalue())
        self.assertTrue(logged2[-1].startswith("ANDROID_EXPORT: "))


if __name__ == "__main__":
    unittest.main()
