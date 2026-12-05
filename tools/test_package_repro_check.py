# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for tools/package_repro_check.py: every kind of package difference is named (#324)."""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import sys
import tempfile
import unittest
import warnings
import zipfile
import zlib
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import package_repro_check  # noqa: E402

_BODY = (b"nakagawa " * 20000) + bytes(range(256)) * 40


def _write_zip(path: Path, entries, *, level=9, date=(2026, 10, 1, 0, 0, 0), attr=0o100644 << 16, comment=b""):
    with zipfile.ZipFile(path, "w") as archive:
        for name, data in entries:
            info = zipfile.ZipInfo(name, date)
            info.create_system = 3
            info.external_attr = attr
            info.compress_type = zipfile.ZIP_DEFLATED
            info.compress_level = level
            archive.writestr(info, data)
        archive.comment = comment


class CompareZipTests(unittest.TestCase):
    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)
        self.entries = [("bin/a.exe", _BODY), ("docs/b.md", b"# b\n"), ("empty.txt", b"")]

    def tearDown(self):
        self._temp.cleanup()

    def _pair(self, **second):
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, self.entries)
        _write_zip(two, second.pop("entries", self.entries), **second)
        return one, two

    def _kinds(self, first, second):
        report = package_repro_check.compare(first, second)
        return report, sorted({item["kind"] for item in report["differences"]})

    def test_identical_zips_are_identical(self):
        report, kinds = self._kinds(*self._pair())
        self.assertTrue(report["identical"])
        self.assertEqual(kinds, [])
        self.assertEqual(report["sha256"]["first"], report["sha256"]["second"])

    def test_entry_time_permissions_and_comment_are_named(self):
        _, kinds = self._kinds(*self._pair(date=(2026, 10, 2, 0, 0, 0)))
        self.assertEqual(kinds, ["date_time"])
        _, kinds = self._kinds(*self._pair(attr=0o100755 << 16))
        self.assertEqual(kinds, ["external_attr"])
        _, kinds = self._kinds(*self._pair(comment=b"built here"))
        self.assertEqual(kinds, ["archive-comment"])

    def test_changed_content_and_missing_entries_are_named(self):
        changed = [("bin/a.exe", _BODY + b"!"), ("docs/b.md", b"# b\n"), ("empty.txt", b"")]
        report, kinds = self._kinds(*self._pair(entries=changed))
        self.assertIn("content", kinds)
        self.assertEqual([item["entry"] for item in report["differences"] if item["kind"] == "content"],
                         ["bin/a.exe"])
        fewer = self.entries[:2]
        report, kinds = self._kinds(*self._pair(entries=fewer))
        self.assertEqual(kinds, ["only-in-first"])
        self.assertEqual(report["differences"][0]["entry"], "empty.txt")

    def test_entry_order_is_named(self):
        _, kinds = self._kinds(*self._pair(entries=list(reversed(self.entries))))
        self.assertIn("entry-order", kinds)

    def test_same_content_deflated_differently_is_a_compression_difference_only(self):
        report, kinds = self._kinds(*self._pair(level=1))
        self.assertFalse(report["identical"])
        self.assertIn("compressed-bytes", kinds)
        self.assertNotIn("content", kinds)

    def test_an_entry_that_only_moved_is_not_a_difference(self):
        # An earlier entry changes size, so every later entry sits at another offset: only the first differs.
        shifted = [("a.txt", b"short")] + self.entries
        base = [("a.txt", b"a much longer first entry")] + self.entries
        one, two = self.root / "base.zip", self.root / "shifted.zip"
        _write_zip(one, base)
        _write_zip(two, shifted)
        report = package_repro_check.compare(one, two)
        self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                         [("content", "a.txt")])

    def test_listing_is_limited_per_kind_and_counts_stay_complete(self):
        many = [(f"f{i}.txt", b"x") for i in range(10)]
        one, two = self.root / "m1.zip", self.root / "m2.zip"
        _write_zip(one, many)
        _write_zip(two, many, date=(2026, 10, 2, 0, 0, 0))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(package_repro_check.main([str(one), str(two), "--limit", "3"]), 1)
        text = out.getvalue()
        self.assertIn("DIFFERENT: 10 difference(s)", text)
        self.assertEqual(text.count("[date_time] f"), 3)
        self.assertIn("7 more (10 in all)", text)

    def test_cli_exit_codes_and_json(self):
        one, two = self._pair()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(package_repro_check.main([str(one), str(two)]), 0)
        self.assertTrue(out.getvalue().startswith("IDENTICAL "))
        other = self.root / "three.zip"
        _write_zip(other, self.entries, date=(2026, 10, 3, 0, 0, 0))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(package_repro_check.main([str(one), str(other), "--json"]), 1)
        self.assertFalse(json.loads(out.getvalue())["identical"])
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertEqual(package_repro_check.main([str(one), str(self.root)]), 2)
        self.assertIn("FAIL", err.getvalue())


def _write_zip_tweaked(path: Path, entries, *, tweak=None, extra=b""):
    """Like ``_write_zip``, with an extra field on every entry and ``tweak(info)`` applied to each entry's
    central-directory record before the archive is closed."""
    with zipfile.ZipFile(path, "w") as archive:
        for name, data in entries:
            info = zipfile.ZipInfo(name, (2026, 10, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = 0o100644 << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            info.compress_level = 9
            info.extra = extra
            archive.writestr(info, data)
        if tweak is not None:
            for info in archive.filelist:
                tweak(info)


def _run_main(argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = package_repro_check.main([str(item) for item in argv])
    return code, out.getvalue(), err.getvalue()


class ZipVerdictTests(unittest.TestCase):
    """A release is called reproducible only when two builds are byte-identical, and every difference is named."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)
        self.entries = [("bin/a.exe", _BODY), ("docs/b.md", b"# b\n")]

    def tearDown(self):
        self._temp.cleanup()

    def _differences(self, first, second):
        return [(item["kind"], item["entry"]) for item in package_repro_check.compare(first, second)["differences"]]

    def test_each_header_field_that_differs_is_named_alone(self):
        """Two builds that differ only in one header field are DIFFERENT, and the report names that field."""
        changes = {
            "create_system": lambda info: setattr(info, "create_system", 0),
            "create_version": lambda info: setattr(info, "create_version", info.create_version + 1),
            "extract_version": lambda info: setattr(info, "extract_version", info.extract_version + 1),
            "flag_bits": lambda info: setattr(info, "flag_bits", info.flag_bits ^ 0x02),
            "compress_type": lambda info: setattr(info, "compress_type", zipfile.ZIP_STORED),
            "extra": lambda info: setattr(info, "extra", b"\x99\x99\x00\x00"),
            "comment": lambda info: setattr(info, "comment", b"note"),
        }
        one = self.root / "one.zip"
        _write_zip_tweaked(one, self.entries)
        for field, tweak in changes.items():
            with self.subTest(field=field):
                two = self.root / f"{field}.zip"
                _write_zip_tweaked(two, self.entries, tweak=tweak)
                report = package_repro_check.compare(one, two)
                self.assertFalse(report["identical"])
                self.assertEqual({item["kind"] for item in report["differences"]}, {field})
                self.assertEqual(len(report["differences"]), len(self.entries))
                self.assertEqual(_run_main([one, two])[0], 1)

    def test_documented_cause_names_appear_in_the_listing(self):
        """The report uses the names the tool's documentation promises, so a reader can match cause to text."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, self.entries)
        _write_zip(two, self.entries, date=(2026, 10, 2, 0, 0, 0), attr=0o100755 << 16)
        text = _run_main([one, two])[1]
        self.assertIn("entry time:", text)
        self.assertIn("permission bits:", text)
        _write_zip_tweaked(one, self.entries)
        _write_zip_tweaked(two, self.entries, tweak=lambda info: setattr(info, "create_system", 0))
        self.assertIn("creating system:", _run_main([one, two])[1])
        _write_zip_tweaked(two, self.entries, tweak=lambda info: setattr(info, "extra", b"\x99\x99\x00\x00"))
        self.assertIn("extra fields:", _run_main([one, two])[1])

    def test_a_size_change_or_a_checksum_change_alone_is_a_content_difference(self):
        """The unpacked content differs when the size differs, or when only the checksum differs."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, [("x.bin", b"aaaa")])
        _write_zip(two, [("x.bin", b"aaab")])
        self.assertEqual(self._differences(one, two), [("content", "x.bin")])
        # Appending a block's own CRC-32 gives every such block the same CRC-32: equal CRC, different size.
        short = b"abc" + zlib.crc32(b"abc").to_bytes(4, "little")
        long = b"abcdef" + zlib.crc32(b"abcdef").to_bytes(4, "little")
        self.assertEqual(zlib.crc32(short), zlib.crc32(long))
        _write_zip(one, [("x.bin", short)])
        _write_zip(two, [("x.bin", long)])
        self.assertEqual(self._differences(one, two), [("content", "x.bin")])

    def test_a_deflate_stream_that_differs_at_the_same_size_is_found(self):
        """Same content and same stored size, but other stored bytes: the builds differ, in compressed bytes only."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip_tweaked(one, self.entries, extra=b"\x99\x99\x04\x00abcd")
        data = bytearray(one.read_bytes())
        with zipfile.ZipFile(one) as archive:
            info = archive.getinfo("bin/a.exe")
        header = data[info.header_offset:info.header_offset + 30]
        start = (info.header_offset + 30 + int.from_bytes(header[26:28], "little")
                 + int.from_bytes(header[28:30], "little"))
        data[start + info.compress_size - 1] ^= 0x01
        two.write_bytes(bytes(data))
        report = package_repro_check.compare(one, two)
        self.assertFalse(report["identical"])
        self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                         [("compressed-bytes", "bin/a.exe")])
        self.assertEqual(_run_main([one, two])[0], 1)

    def test_a_difference_past_the_first_read_chunk_is_found(self):
        """Packages are read in chunks; a byte that differs after the first chunk still makes the builds DIFFERENT.

        ``_CHUNK`` is made small so the synthetic archives span many chunks."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        with mock.patch.object(package_repro_check, "_CHUNK", 64):
            # Whole-file hash: only the last entry's content differs, far past the first 64 bytes.
            _write_zip(one, self.entries + [("z.txt", b"one")])
            _write_zip(two, self.entries + [("z.txt", b"two")])
            self.assertGreater(one.stat().st_size, 64 * 4)
            report = package_repro_check.compare(one, two)
            self.assertFalse(report["identical"])
            self.assertEqual(self._differences(one, two), [("content", "z.txt")])
            self.assertEqual(_run_main([one, two])[0], 1)
            # Stored stream: same content and size, one stored byte flipped at the end of a long Deflate stream.
            _write_zip(one, self.entries)
            data = bytearray(one.read_bytes())
            with zipfile.ZipFile(one) as archive:
                info = archive.getinfo("bin/a.exe")
            self.assertGreater(info.compress_size, 64 * 4)
            header = data[info.header_offset:info.header_offset + 30]
            start = (info.header_offset + 30 + int.from_bytes(header[26:28], "little")
                     + int.from_bytes(header[28:30], "little"))
            data[start + info.compress_size - 1] ^= 0x01
            two.write_bytes(bytes(data))
            self.assertEqual(self._differences(one, two), [("compressed-bytes", "bin/a.exe")])

    def test_an_unchanged_entry_is_not_blamed_for_the_change_after_it(self):
        """Only the entry whose content changed is reported, not the unchanged entry stored before it."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, [("bin/a.exe", _BODY), ("z.txt", b"one")])
        _write_zip(two, [("bin/a.exe", _BODY), ("z.txt", b"two!")])
        self.assertEqual(self._differences(one, two), [("content", "z.txt")])

    def test_a_duplicate_entry_name_in_either_archive_is_named(self):
        """An archive listing one name twice is not the same package as one listing it once."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, self.entries)
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            _write_zip(two, self.entries + [self.entries[1]])
        for first, second in ((one, two), (two, one)):
            with self.subTest(first=first.name):
                report = package_repro_check.compare(first, second)
                self.assertFalse(report["identical"])
                self.assertIn("duplicate-entry", {item["kind"] for item in report["differences"]})

    def test_missing_entries_are_listed_by_side_in_name_order_with_their_size(self):
        """Each missing entry is named under the side that has it, sorted by name, with its unpacked size."""
        names = [f"{letter}.bin" for letter in "zmqcwakexb"]
        extras = [(name, _BODY) for name in names]
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, self.entries + extras)
        _write_zip(two, self.entries)
        report = package_repro_check.compare(one, two)
        self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                         [("only-in-first", name) for name in sorted(names)])
        self.assertEqual({item["detail"] for item in report["differences"]}, {f"{len(_BODY)} bytes"})
        report = package_repro_check.compare(two, one)
        self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                         [("only-in-second", name) for name in sorted(names)])
        self.assertEqual({item["detail"] for item in report["differences"]}, {f"{len(_BODY)} bytes"})

    def test_data_outside_the_entries_is_reported_as_unexplained(self):
        """Files that differ though every entry matches are never called identical, and the cause is said."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, self.entries)
        two.write_bytes(one.read_bytes() + b"\0" * 16)
        report = package_repro_check.compare(one, two)
        self.assertFalse(report["identical"])
        self.assertEqual([item["kind"] for item in report["differences"]], ["unexplained"])
        code, text, _ = _run_main([one, two])
        self.assertEqual(code, 1)
        self.assertIn("[unexplained]", text)


class CommandLineTests(unittest.TestCase):
    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)

    def tearDown(self):
        self._temp.cleanup()

    def _many(self, count):
        names = [(f"f{i}.txt", b"x") for i in range(count)]
        one, two = self.root / "m1.zip", self.root / "m2.zip"
        _write_zip(one, names)
        _write_zip(two, names, date=(2026, 10, 2, 0, 0, 0))
        return one, two

    def test_identical_prints_the_first_files_sha256_and_exits_0(self):
        """IDENTICAL is followed by the SHA-256 of the package, on the line alone, and the exit code is 0."""
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, [("a.txt", b"a")])
        _write_zip(two, [("a.txt", b"a")])
        expected = hashlib.sha256(one.read_bytes()).hexdigest()
        self.assertEqual(_run_main([one, two]), (0, f"IDENTICAL {expected}\n", ""))
        code, text, _ = _run_main([one, two, "--json"])
        self.assertEqual(code, 0)
        report = json.loads(text)
        self.assertTrue(report["identical"])
        self.assertEqual(report["sha256"], {"first": expected, "second": expected})
        self.assertEqual(report["differences"], [])

    def test_identical_folders_print_identical_alone_and_exit_0(self):
        """Folders have no package hash, so IDENTICAL stands alone, without trailing space."""
        for side in ("a", "b"):
            (self.root / side).mkdir()
            (self.root / side / "x.txt").write_bytes(b"x")
        self.assertEqual(_run_main([self.root / "a", self.root / "b"]), (0, "IDENTICAL\n", ""))

    def test_the_default_lists_forty_of_each_kind(self):
        """Without --limit, the first 40 of each kind are listed and the rest are counted."""
        text = _run_main(self._many(45))[1]
        self.assertIn("DIFFERENT: 45 difference(s)", text)
        self.assertEqual(text.count("[date_time] f"), 40)
        self.assertIn("5 more (45 in all)", text)

    def test_limit_zero_lists_everything_and_a_full_listing_has_no_more_line(self):
        """--limit 0 lists all; a count equal to the limit is listed in full with no "more" line."""
        one, two = self._many(10)
        for argv in (["--limit", "0"], ["--limit", "10"]):
            with self.subTest(argv=argv):
                code, text, _ = _run_main([one, two] + argv)
                self.assertEqual(code, 1)
                self.assertEqual(text.count("[date_time] f"), 10)
                self.assertNotIn("more", text)

    def test_listing_line_shape(self):
        """A difference with an entry reads ``[kind] entry: detail``; one without reads ``[kind] detail``."""
        names = [("a.txt", b"a"), ("b.txt", b"b")]
        one, two = self.root / "one.zip", self.root / "two.zip"
        _write_zip(one, names)
        _write_zip(two, list(reversed(names)))
        lines = _run_main([one, two])[1].splitlines()
        self.assertIn("  [entry-order] the shared entries are stored in a different order", lines)
        _write_zip(two, names, date=(2026, 10, 2, 0, 0, 0))
        lines = _run_main([one, two])[1].splitlines()
        self.assertTrue(any(line.startswith("  [date_time] a.txt: entry time: ") for line in lines))

    def test_inputs_that_cannot_be_compared_exit_2_with_a_message(self):
        """Not-a-ZIP, a missing path, a file against a folder, and a read error exit 2 and say FAIL, never a trace."""
        first, second = self.root / "a.txt", self.root / "b.txt"
        first.write_bytes(b"not a zip")
        second.write_bytes(b"another one")
        code, out, err = _run_main([first, second])
        self.assertEqual((code, out), (2, ""))
        self.assertIn("package_repro_check: FAIL:", err)
        for argv in ([first, self.root], [self.root / "missing", self.root / "missing2"],
                     [self.root, first], [self.root / "missing", first]):
            with self.subTest(argv=[Path(item).name for item in argv]):
                code, out, err = _run_main(argv)
                self.assertEqual((code, out), (2, ""))
                self.assertIn("give two ZIP files or two folders", err)
        with mock.patch.object(package_repro_check, "sha256_file", side_effect=PermissionError("denied")):
            code, out, err = _run_main([first, second])
        self.assertEqual((code, out), (2, ""))
        self.assertIn("denied", err)


class CompareFolderTests(unittest.TestCase):
    def test_folder_differences_are_named_by_path(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for side in ("a", "b"):
                (root / side / "bin").mkdir(parents=True)
                (root / side / "bin" / "x.dll").write_bytes(b"same")
                (root / side / "SBOM.json").write_bytes(b"one")
            self.assertTrue(package_repro_check.compare(root / "a", root / "b")["identical"])
            (root / "b" / "SBOM.json").write_bytes(b"two")
            (root / "b" / "extra.txt").write_bytes(b"x")
            report = package_repro_check.compare(root / "a", root / "b")
            self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                             [("only-in-second", "extra.txt"), ("content", "SBOM.json")])

    def test_files_on_the_first_side_only_and_nested_changes_are_named_by_path(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for side in ("a", "b"):
                (root / side / "bin").mkdir(parents=True)
                (root / side / "bin" / "x.dll").write_bytes(b"same")
            (root / "b" / "bin" / "x.dll").write_bytes(b"diff")
            (root / "a" / "bin" / "only.txt").write_bytes(b"xx")
            report = package_repro_check.compare(root / "a", root / "b")
            self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                             [("only-in-first", "bin/only.txt"), ("content", "bin/x.dll")])

    def test_the_same_empty_folder_on_both_sides_is_identical(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for side in ("a", "b"):
                (root / side / "prereqs").mkdir(parents=True)
                (root / side / "x.txt").write_bytes(b"x")
            self.assertTrue(package_repro_check.compare(root / "a", root / "b")["identical"])

    def test_an_empty_root_is_not_listed_as_an_entry(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "a").mkdir()
            (root / "b").mkdir()
            (root / "b" / "x.txt").write_bytes(b"x")
            report = package_repro_check.compare(root / "a", root / "b")
            self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                             [("only-in-second", "x.txt")])

    def test_an_empty_folder_is_a_difference(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for side in ("a", "b"):
                (root / side).mkdir()
                (root / side / "x.txt").write_bytes(b"x")
            (root / "b" / "prereqs" / "tmp").mkdir(parents=True)
            report = package_repro_check.compare(root / "a", root / "b")
            self.assertFalse(report["identical"])
            self.assertEqual([(item["kind"], item["entry"]) for item in report["differences"]],
                             [("only-in-second", "prereqs/tmp/")])


if __name__ == "__main__":
    unittest.main()
