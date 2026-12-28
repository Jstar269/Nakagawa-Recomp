# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the per-user PSP system-font import: PGF checks, slot classification, manifest v2,
per-slot status, removal, and the nk_cli commands. Every font is a synthetic image built with
tools/pgf_writer.py; no real font is used."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import re
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools"))

from nk_core import fonts as fonts_module  # noqa: E402
from nk_core.fonts import (  # noqa: E402
    FONT_NAME_OFFSET,
    FONT_NAME_SIZE,
    KNOWN_REPLACEMENT_SHA256,
    LATIN_INDEX_FILES,
    PROJECT_LATIN_INDEX_FILES,
    PROJECT_STANDIN_NAME_PREFIX,
    REPLACEMENT_NOTE,
    FontImportError,
    FontValidationError,
    get_font_cache_dir,
    import_fonts,
    inspect_font_cache,
    is_replacement_font,
    latin_index_states,
    own_font_count,
    remove_imports,
    resolve_font_directory,
    resolve_latin_index,
    slot_states,
    validate_pgf_data,
    validate_pgf_file,
)
from tools.pgf_writer import Glyph, build_pgf  # noqa: E402

SLOT_FILE = {"japanese": "nkjpn.pgf", "latin": "nkltn.pgf", "korean": "nkkr.pgf"}


def _glyph(code: int) -> Glyph:
    return Glyph(code=code, width=2, height=2, samples=(1, 2, 3, 4), row_order=1)


def latin_pgf() -> bytes:
    returned: bytes = build_pgf([_glyph(0x41), _glyph(0x61)], font_name="Nakagawa Test Latin")
    return returned


def latin_strike_pgf(name: str, nominal_em_26_6: int) -> bytes:
    return build_pgf([_glyph(0x41), _glyph(0x61)], font_name=name,
                     nominal_em_26_6=nominal_em_26_6)


def japanese_pgf() -> bytes:
    returned: bytes = build_pgf([_glyph(0x41), _glyph(0x3042)], font_name="Nakagawa Test Japanese")
    return returned


def korean_pgf() -> bytes:
    returned: bytes = build_pgf([_glyph(0x41), _glyph(0xAC00)], font_name="Nakagawa Test Korean")
    return returned


def dense_pgf() -> bytes:
    returned: bytes = build_pgf([_glyph(code) for code in range(0x41, 0x5B)], font_name="Nakagawa Test Dense")
    return returned


def sparse_pgf() -> bytes:
    returned: bytes = build_pgf([_glyph(0x41), _glyph(0x5A)], font_name="Nakagawa Test Sparse")
    return returned


class FontProvisioningTests(unittest.TestCase):
    def setUp(self) -> None:
        self._temp_dir = tempfile.TemporaryDirectory()
        self.temp_path = Path(self._temp_dir.name)

    def tearDown(self) -> None:
        self._temp_dir.cleanup()

    def _folder(self, name: str, files: dict) -> Path:
        folder = self.temp_path / name
        folder.mkdir(parents=True, exist_ok=True)
        for file_name, data in files.items():
            (folder / file_name).write_bytes(data)
        return folder

    # Reader acceptance and refusals -------------------------------------------------------

    def test_dense_and_sparse_pgfs_are_accepted_with_their_facts(self) -> None:
        dense = validate_pgf_data(dense_pgf(), "dense.pgf")
        self.assertEqual(dense["glyph_count"], 26)
        self.assertEqual(dense["char_map_count"], 26)
        self.assertFalse(dense["sparse"])
        self.assertEqual(dense["sha256"], hashlib.sha256(dense_pgf()).hexdigest())
        sparse = validate_pgf_data(sparse_pgf(), "sparse.pgf")
        self.assertEqual(sparse["glyph_count"], 2)
        self.assertGreater(sparse["char_map_count"], sparse["glyph_count"])
        self.assertTrue(sparse["sparse"])

    def test_truncated_and_bad_magic_are_refused_by_name(self) -> None:
        with self.assertRaises(FontValidationError) as truncated:
            validate_pgf_data(dense_pgf()[:100], "truncated.pgf")
        self.assertIn("truncated", str(truncated.exception))
        self.assertIn("truncated.pgf", str(truncated.exception))
        bad = bytearray(dense_pgf())
        bad[4:8] = b"BAD0"
        with self.assertRaises(FontValidationError) as magic:
            validate_pgf_data(bytes(bad), "bad_magic.pgf")
        self.assertIn("invalid PGF magic", str(magic.exception))

    def test_first_after_last_revision_four_and_412_under_revision_two_are_refused(self) -> None:
        image = bytearray(dense_pgf())
        image[0xB6:0xB8] = struct.pack("<H", 0x5B)
        with self.assertRaisesRegex(FontValidationError, "corrupt glyph indices"):
            validate_pgf_data(bytes(image), "range.pgf")
        image = bytearray(dense_pgf())
        image[8:12] = struct.pack("<i", 4)
        with self.assertRaisesRegex(FontValidationError, "unsupported revision"):
            validate_pgf_data(bytes(image), "revision4.pgf")
        image = bytearray(dense_pgf())
        image[2:4] = struct.pack("<H", 412)
        with self.assertRaisesRegex(FontValidationError, "header size"):
            validate_pgf_data(bytes(image), "header412.pgf")

    def test_file_over_sixteen_mib_is_refused_unread(self) -> None:
        big = self.temp_path / "big.pgf"
        with big.open("wb") as handle:
            handle.truncate(16 * 1024 * 1024 + 1)
        with self.assertRaisesRegex(FontValidationError, "16 MiB"):
            validate_pgf_file(big)

    def test_slot_classification_follows_coverage_not_name(self) -> None:
        self.assertEqual(validate_pgf_data(latin_pgf())["slot"], "latin")
        self.assertEqual(validate_pgf_data(japanese_pgf())["slot"], "japanese")
        self.assertEqual(validate_pgf_data(korean_pgf())["slot"], "korean")
        digits = build_pgf([_glyph(0x30 + i) for i in range(10)], font_name="Nakagawa Test Digits")
        self.assertIsNone(validate_pgf_data(digits)["slot"])
        mixed = build_pgf([_glyph(0x3042), _glyph(0xAC00)], font_name="Nakagawa Test Mixed")
        self.assertIsNone(validate_pgf_data(mixed)["slot"])
        # Fonts whose embedded name names another slot: only coverage decides.
        named_latin = build_pgf([_glyph(0x41), _glyph(0x3042)], font_name="Nakagawa Test Latin")
        self.assertEqual(validate_pgf_data(named_latin)["slot"], "japanese")
        named_japanese = build_pgf([_glyph(0x41), _glyph(0xAC00)], font_name="Nakagawa Test Japanese")
        self.assertEqual(validate_pgf_data(named_japanese)["slot"], "korean")
        named_korean = build_pgf([_glyph(0x41), _glyph(0x61)], font_name="Nakagawa Test Korean")
        self.assertEqual(validate_pgf_data(named_korean)["slot"], "latin")

    # Import, classify, manifest, status, and removal in a scratch folder --------------------

    def test_import_classifies_writes_manifest_v2_and_removes(self) -> None:
        source = self._folder("usb_folder", {
            "whatever_name.pgf": japanese_pgf(),
            "UPPER.PGF": latin_pgf(),
            "fontB.pgf": korean_pgf(),
            "readme.txt": b"not a font",
        })
        user_data = self.temp_path / "user_data"
        result = import_fonts(source, user_data_root=user_data)
        self.assertEqual(result["imported_count"], 3)
        self.assertEqual(result["status"], "OK")

        cache = get_font_cache_dir(user_data)
        self.assertEqual(cache, user_data / "fonts" / "v2")
        for name in SLOT_FILE.values():
            self.assertTrue((cache / name).is_file(), name)
        manifest = json.loads((cache / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema_version"], 2)
        self.assertIn("import_time", manifest)
        self.assertEqual(sorted(manifest["files"]), sorted(SLOT_FILE.values()))
        entry = manifest["files"]["nkjpn.pgf"]
        self.assertEqual(entry["slot"], "japanese")
        self.assertEqual(entry["source"], "user")
        self.assertEqual(entry["reader_version"], 1)
        self.assertEqual(entry["size"], len(japanese_pgf()))
        self.assertEqual(entry["sha256"], hashlib.sha256(japanese_pgf()).hexdigest())

        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")
        self.assertEqual(resolve_font_directory(user_data_root=user_data), cache)
        states = slot_states(user_data_root=user_data)
        self.assertEqual({slot: states[slot]["source"] for slot in states}, {
            "japanese": "user", "latin": "user", "korean": "user",
        })
        self.assertIn("your imported font", states["japanese"]["detail"])

        # The originals are untouched by the import.
        self.assertEqual((source / "whatever_name.pgf").read_bytes(), japanese_pgf())

        removed = remove_imports(user_data_root=user_data)
        self.assertEqual(removed, 3)
        self.assertFalse((cache / "manifest.json").exists())
        for name in SLOT_FILE.values():
            self.assertFalse((cache / name).exists(), name)
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "MISSING")
        self.assertTrue((source / "whatever_name.pgf").is_file())

    def test_refused_files_are_reported_and_the_rest_import(self) -> None:
        source = self._folder("mixed", {
            "good.pgf": latin_pgf(),
            "broken.pgf": dense_pgf()[:100],
            "not-a-font.pgf": b"not a font at all",
        })
        result = import_fonts(source, user_data_root=self.temp_path / "ud")
        self.assertEqual(result["imported_count"], 1)
        details = {outcome["name"]: outcome["detail"] for outcome in result["outcomes"]}
        self.assertIn("truncated", details["broken.pgf"])
        self.assertTrue(details["not-a-font.pgf"].startswith("refused:"))
        self.assertIn("imported as the Latin font", details["good.pgf"])

    def test_duplicate_slot_needs_a_choice_and_the_choice_is_imported(self) -> None:
        source = self._folder("dupes", {"first.pgf": latin_pgf(), "second.pgf": latin_pgf()})
        user_data = self.temp_path / "ud"
        result = import_fonts(source, user_data_root=user_data)
        self.assertEqual(result["imported_count"], 0)
        self.assertNotIn("nkltn.pgf", result["files"])
        with self.assertRaises(FontImportError):
            import_fonts(source, user_data_root=user_data, choose={"latin": "missing.pgf"})
        result = import_fonts(source, user_data_root=user_data, choose={"latin": "second.pgf"})
        self.assertEqual(result["imported_count"], 1)
        self.assertEqual(result["slots"], {"latin": "nkltn.pgf"})

    def test_named_latin_files_import_to_distinct_indices_and_preserve_strike_metrics(self) -> None:
        source = self._folder("named_latin", {
            "ltn0.pgf": latin_strike_pgf("Nakagawa Latin Small", 7 * 64),
            "ltn8.pgf": latin_strike_pgf("Nakagawa Latin Large", 17 * 64),
        })
        user_data = self.temp_path / "ud"
        result = import_fonts(source, user_data_root=user_data)
        self.assertEqual(result["imported_count"], 2)
        self.assertEqual(result["latin_indices"], {"0": "ltn0.pgf", "8": "ltn8.pgf"})
        cache = get_font_cache_dir(user_data)
        self.assertTrue((cache / "ltn0.pgf").is_file())
        self.assertTrue((cache / "ltn8.pgf").is_file())
        manifest = json.loads((cache / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["files"], {})
        self.assertEqual(sorted(manifest["latin_indices"]), ["ltn0.pgf", "ltn8.pgf"])
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")

        self.assertEqual(resolve_latin_index(user_data, None, 0),
                         {"source": "user", "served_index": 0})
        self.assertEqual(resolve_latin_index(user_data, None, 8),
                         {"source": "user", "served_index": 8})
        small = (cache / "ltn0.pgf").read_bytes()
        large = (cache / "ltn8.pgf").read_bytes()
        self.assertNotEqual(struct.unpack_from("<i", small, 0x24)[0],
                            struct.unpack_from("<i", large, 0x24)[0])
        self.assertNotEqual(small[0x35:0x75].split(b"\0", 1)[0],
                            large[0x35:0x75].split(b"\0", 1)[0])

    def test_latin_index_fallback_stays_in_its_size_group_then_uses_project(self) -> None:
        source = self._folder("named_latin", {
            "legacy.pgf": latin_pgf(),
            "ltn0.pgf": latin_strike_pgf("Nakagawa Latin Small", 7 * 64),
        })
        user_data = self.temp_path / "ud"
        project = self.temp_path / "project"
        (project / "font").mkdir(parents=True)
        (project / "font" / "nkltn.pgf").write_bytes(
            latin_strike_pgf("Nakagawa Project Latin", 12 * 64)
        )
        import_fonts(source, user_data_root=user_data)

        self.assertEqual(resolve_latin_index(user_data, project / "font", 1),
                         {"source": "user", "served_index": 0})
        # Index 8, the first entry of the second eight-entry group, cannot borrow ltn0.
        self.assertEqual(resolve_latin_index(user_data, project / "font", 8),
                         {"source": "project", "served_index": -1, "project_file": "nkltn.pgf",
                          "project_style_index": 0})
        states = latin_index_states(user_data, project_root=project)
        self.assertIn("missing; fallback ltn0.pgf", states[1]["detail"])
        self.assertIn("missing; project nkltn.pgf", states[8]["detail"])

        # #1300: the second size group has its own project strike.
        (project / "font" / "nkltns.pgf").write_bytes(
            latin_strike_pgf("Nakagawa Project Latin Second", 7 * 64)
        )
        self.assertEqual(resolve_latin_index(user_data, project / "font", 8),
                         {"source": "project", "served_index": -1, "project_file": "nkltns.pgf",
                          "project_style_index": 8})
        states = latin_index_states(user_data, project_root=project)
        self.assertIn("missing; project nkltns.pgf", states[8]["detail"])
        (project / "font" / "nkltns.pgf").unlink()

        # The legacy one-file import is used only after the project font is unavailable.
        (project / "font" / "nkltn.pgf").unlink()
        self.assertEqual(resolve_latin_index(user_data, project / "font", 8),
                         {"source": "user", "served_index": -2})

    def test_each_latin_index_serves_its_own_project_face_then_its_group_regular(self) -> None:
        """#2005: the project ships a face per Latin index; one used to serve all eight styles."""
        project = self.temp_path / "styles" / "font"
        project.mkdir(parents=True)
        for name, size in (("nkltn.pgf", 12), ("nkltn5.pgf", 12), ("nkltns.pgf", 7), ("nkltn14.pgf", 7)):
            project.joinpath(name).write_bytes(latin_strike_pgf(f"Nakagawa Project {name[:-4]}", size * 64))
        user_data = self.temp_path / "no-imports"
        expected = {
            0: ("nkltn.pgf", 0), 5: ("nkltn5.pgf", 5), 3: ("nkltn.pgf", 0),
            8: ("nkltns.pgf", 8), 14: ("nkltn14.pgf", 14), 13: ("nkltns.pgf", 8),
        }
        for index, (name, style) in expected.items():
            with self.subTest(index=index):
                self.assertEqual(resolve_latin_index(user_data, project, index),
                                 {"source": "project", "served_index": -1, "project_file": name,
                                  "project_style_index": style})
        # Without the second group's regular face, its other faces fall back to the first group's.
        (project / "nkltns.pgf").unlink()
        self.assertEqual(resolve_latin_index(user_data, project, 13),
                         {"source": "project", "served_index": -1, "project_file": "nkltn.pgf",
                          "project_style_index": 0})
        self.assertEqual(len(PROJECT_LATIN_INDEX_FILES), 16)
        self.assertEqual(len(set(PROJECT_LATIN_INDEX_FILES)), 16)

    def test_legacy_only_latin_import_stays_in_use_with_project_and_cache_font_dirs(self) -> None:
        source = self._folder("legacy_only_latin", {"nkltn.pgf": latin_pgf()})
        user_data = self.temp_path / "legacy-user-data"
        project = self.temp_path / "legacy-project" / "font"
        project.mkdir(parents=True)
        (project / "nkltn.pgf").write_bytes(latin_strike_pgf("Nakagawa Project Latin", 12 * 64))
        import_fonts(source, user_data_root=user_data)

        self.assertEqual(resolve_latin_index(user_data, project, 0),
                         {"source": "user", "served_index": -2})
        self.assertEqual(resolve_latin_index(user_data, project, 15),
                         {"source": "user", "served_index": -2})
        self.assertEqual(resolve_latin_index(user_data, get_font_cache_dir(user_data), 8),
                         {"source": "user", "served_index": -2})
        states = latin_index_states(user_data, project_root=project.parent)
        self.assertEqual(len(states), 16)
        self.assertTrue(
            all(state["source"] == "user" and "legacy nkltn.pgf" in state["detail"] for state in states)
        )

    def test_latin_index_nearest_tie_prefers_the_lower_same_group_index(self) -> None:
        source = self._folder("latin_tie", {
            "ltn0.pgf": latin_strike_pgf("Nakagawa Latin Lower", 7 * 64),
            "ltn2.pgf": latin_strike_pgf("Nakagawa Latin Upper", 9 * 64),
        })
        user_data = self.temp_path / "ud"
        import_fonts(source, user_data_root=user_data)
        self.assertEqual(resolve_latin_index(user_data, None, 1),
                         {"source": "user", "served_index": 0})

    def test_remove_latin_removes_legacy_and_all_indexed_imports(self) -> None:
        source = self._folder("named_latin", {
            "legacy.pgf": latin_pgf(),
            "ltn0.pgf": latin_strike_pgf("Nakagawa Latin Small", 7 * 64),
            "ltn8.pgf": latin_strike_pgf("Nakagawa Latin Large", 17 * 64),
        })
        user_data = self.temp_path / "ud"
        import_fonts(source, user_data_root=user_data)
        cache = get_font_cache_dir(user_data)
        self.assertEqual(remove_imports(user_data_root=user_data, slots=["latin"]), 3)
        for name in ("nkltn.pgf", "ltn0.pgf", "ltn8.pgf"):
            self.assertFalse((cache / name).exists())

    def test_incremental_import_keeps_other_slots(self) -> None:
        user_data = self.temp_path / "ud"
        first = self._folder("first", {"a.pgf": japanese_pgf()})
        import_fonts(first, user_data_root=user_data)
        second = self._folder("second", {"b.pgf": korean_pgf()})
        import_fonts(second, user_data_root=user_data)
        states = slot_states(user_data_root=user_data)
        self.assertEqual(states["japanese"]["source"], "user")
        self.assertEqual(states["korean"]["source"], "user")
        self.assertEqual(states["latin"]["source"], "none")

    def test_a_failed_read_of_the_manifest_stops_an_import_and_loses_nothing(self) -> None:
        first = self._folder("first", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf()})
        third = self._folder("third", {"c.pgf": korean_pgf()})
        user_data = self.temp_path / "ud"
        import_fonts(first, user_data_root=user_data)
        cache = get_font_cache_dir(user_data)
        manifest = cache / "manifest.json"
        before = {path.name: path.read_bytes() for path in cache.iterdir()}
        fonts_module._load_manifest_cached.cache_clear()
        real_open = Path.open

        def held(path: Path, *args, **kwargs):
            if path.name == "manifest.json":
                raise PermissionError(13, "held by another program")
            return real_open(path, *args, **kwargs)

        with mock.patch.object(Path, "open", held):
            with self.assertRaisesRegex(FontImportError, "couldn't be read. Nothing was changed"):
                import_fonts(third, user_data_root=user_data)
            # Naming one slot would drop the entries of the others with the manifest.
            with self.assertRaisesRegex(FontImportError, "couldn't be read. Nothing was removed"):
                remove_imports(user_data_root=user_data, slots=["latin"])
            status, message = inspect_font_cache(user_data_root=user_data)
            self.assertEqual((status, message), (
                "INVALID", "The list of your imported fonts couldn't be read. Try again."))
        self.assertEqual({path.name: path.read_bytes() for path in cache.iterdir()}, before)
        self.assertTrue(manifest.is_file())

        # The failed read is not remembered, and the third font joins the other two.
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")
        import_fonts(third, user_data_root=user_data)
        states = slot_states(user_data_root=user_data)
        self.assertEqual({slot: state["source"] for slot, state in states.items()},
                         {"japanese": "user", "latin": "user", "korean": "user"})

    def test_a_damaged_manifest_stops_an_import_until_the_fonts_are_removed(self) -> None:
        first = self._folder("first", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf()})
        third = self._folder("third", {"c.pgf": korean_pgf()})
        user_data = self.temp_path / "ud"
        manifest = get_font_cache_dir(user_data) / "manifest.json"
        # The last one nests deeper than the JSON reader goes: a RecursionError, not a ValueError.
        for damaged in ("", "{invalid json", "[" * 100_000):
            with self.subTest(manifest=damaged[:20]):
                import_fonts(first, user_data_root=user_data)
                manifest.write_text(damaged, encoding="utf-8")
                with self.assertRaisesRegex(FontImportError, "is damaged.*fonts remove --all"):
                    import_fonts(third, user_data_root=user_data)
                self.assertEqual(manifest.read_text(encoding="utf-8"), damaged)
                self.assertFalse((manifest.parent / "nkkr.pgf").exists())
                self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "INVALID")
                self.assertEqual({state["source"] for state in slot_states(user_data_root=user_data).values()},
                                 {"none"})
                self.assertEqual(remove_imports(user_data_root=user_data), 2)
                self.assertFalse(manifest.exists())
                import_fonts(third, user_data_root=user_data)
                self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")
                remove_imports(user_data_root=user_data)

    def test_a_crash_while_a_font_is_replaced_leaves_a_manifest_that_vouches_for_it(self) -> None:
        class Crash(BaseException):
            pass

        old = {"jpn0.pgf": japanese_pgf(), "latin.pgf": latin_pgf(),
               "ltn3.pgf": latin_strike_pgf("Nakagawa Latin Old", 7 * 64)}
        new = {"latin.pgf": latin_strike_pgf("Nakagawa Latin Generic", 9 * 64),
               "ltn3.pgf": latin_strike_pgf("Nakagawa Latin New", 8 * 64)}
        real_replace = os.replace
        # Stop before replacement 0 (the first manifest), 1, 2 (the fonts) and 3 (the last manifest).
        for stop in range(4):
            with self.subTest(stop=stop):
                user_data = self.temp_path / f"ud-{stop}"
                import_fonts(self._folder(f"old-{stop}", old), user_data_root=user_data)
                cache = get_font_cache_dir(user_data)
                done: list[str] = []

                def crash(source, target, *, done=done, stop=stop) -> None:
                    if len(done) == stop:
                        raise Crash
                    done.append(Path(target).name)
                    real_replace(source, target)

                changed = self._folder(f"new-{stop}", new)
                with mock.patch.object(fonts_module.os, "replace", crash), self.assertRaises(Crash):
                    import_fonts(changed, user_data_root=user_data)
                fonts_module._load_manifest_cached.cache_clear()
                fonts_module._inspect_file_cached.cache_clear()
                self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")
                self.assertEqual(done, ["manifest.json", "nkltn.pgf", "ltn3.pgf"][:stop])
                self.assertEqual((cache / "nkltn.pgf").read_bytes() == new["latin.pgf"], stop >= 2)
                self.assertEqual((cache / "ltn3.pgf").read_bytes() == new["ltn3.pgf"], stop >= 3)
                text = (cache / "manifest.json").read_text(encoding="utf-8")
                self.assertEqual('"next_size": ' in text and '"next_sha256": "' in text, stop >= 1)
                # Other bytes are still refused. They have the same size, and on a coarse file clock the
                # same time, so what was remembered of the file is cleared after each write.
                held = (cache / "ltn3.pgf").read_bytes()
                (cache / "ltn3.pgf").write_bytes(latin_strike_pgf("Nakagawa Latin Other", 6 * 64))
                fonts_module._load_manifest_cached.cache_clear()
                fonts_module._inspect_file_cached.cache_clear()
                self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "INVALID")
                (cache / "ltn3.pgf").write_bytes(held)
                fonts_module._load_manifest_cached.cache_clear()
                fonts_module._inspect_file_cached.cache_clear()
                # The next import of another font settles the list.
                import_fonts(self._folder(f"third-{stop}", {"kr0.pgf": korean_pgf()}), user_data_root=user_data)
                self.assertNotIn('"next_', (cache / "manifest.json").read_text(encoding="utf-8"))
                self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")

    def test_a_replacement_puts_its_names_on_the_disk_before_the_last_manifest(self) -> None:
        user_data = self.temp_path / "ud"
        import_fonts(self._folder("old", {"b.pgf": latin_pgf()}), user_data_root=user_data)
        real_replace = os.replace
        order: list[str] = []

        def replace(source, target) -> None:
            order.append(Path(target).name)
            real_replace(source, target)

        changed = self._folder("new", {"b.pgf": latin_strike_pgf("Nakagawa Latin New", 8 * 64)})
        with (mock.patch.object(fonts_module.os, "replace", replace),
              mock.patch.object(fonts_module, "_sync_folder", lambda _folder: order.append("sync"))):
            import_fonts(changed, user_data_root=user_data)
        self.assertEqual(order, ["manifest.json", "sync", "nkltn.pgf", "sync", "manifest.json"])

    def test_half_of_an_entry_s_next_bytes_is_refused(self) -> None:
        user_data = self.temp_path / "ud"
        import_fonts(self._folder("old", {"b.pgf": latin_pgf(), "ltn3.pgf": latin_pgf()}), user_data_root=user_data)
        manifest = get_font_cache_dir(user_data) / "manifest.json"
        pair = {"next_size": 1, "next_sha256": "0" * 64}
        for group, name in (("files", "nkltn.pgf"), ("latin_indices", "ltn3.pgf")):
            for keys, status in ((("next_size", "next_sha256"), "OK"), (("next_size",), "INVALID"),
                                 (("next_sha256",), "INVALID")):
                with self.subTest(name=name, keys=keys):
                    data = json.loads(manifest.read_text(encoding="utf-8"))
                    for key in pair:
                        data[group][name].pop(key, None)
                    data[group][name].update({key: pair[key] for key in keys})
                    manifest.write_text(json.dumps(data), encoding="utf-8")
                    fonts_module._load_manifest_cached.cache_clear()
                    self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], status)
            for key in pair:
                data[group][name].pop(key, None)
            manifest.write_text(json.dumps(data), encoding="utf-8")

    def test_a_crash_while_fonts_are_removed_leaves_no_name_without_its_file(self) -> None:
        class Crash(BaseException):
            pass

        fonts = {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf(), "ltn3.pgf": latin_pgf()}
        source = self._folder("all", fonts)
        real_unlink = Path.unlink
        for slots, status in ((["latin"], "OK"), (None, "MISSING")):
            with self.subTest(slots=slots):
                user_data = self.temp_path / f"ud-{status}"
                import_fonts(source, user_data_root=user_data)
                cache = get_font_cache_dir(user_data)

                def crash(path: Path, *args, **kwargs) -> None:
                    real_unlink(path, *args, **kwargs)
                    if path.name == "nkltn.pgf":
                        raise Crash

                with mock.patch.object(Path, "unlink", crash), self.assertRaises(Crash):
                    remove_imports(user_data_root=user_data, slots=slots)
                self.assertFalse((cache / "nkltn.pgf").exists())
                self.assertTrue((cache / "ltn3.pgf").exists())
                self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], status)
                # The next removal finds what the first one left.
                remove_imports(user_data_root=user_data)
                self.assertEqual([path.name for path in cache.iterdir()], [".font-cache.lock"])

    def test_a_removal_whose_manifest_cannot_be_written_removes_nothing(self) -> None:
        user_data = self.temp_path / "ud"
        import_fonts(self._folder("all", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf()}), user_data_root=user_data)
        cache = get_font_cache_dir(user_data)
        before = {path.name: path.read_bytes() for path in cache.iterdir()}
        with (mock.patch.object(fonts_module.os, "replace", side_effect=PermissionError(13, "held")),
              self.assertRaisesRegex(FontImportError, "Nothing was removed")):
            remove_imports(user_data_root=user_data, slots=["latin"])
        self.assertEqual({path.name: path.read_bytes() for path in cache.iterdir()}, before)

    def test_remove_clears_an_empty_folder_in_the_place_of_a_font(self) -> None:
        user_data = self.temp_path / "ud"
        import_fonts(self._folder("all", {"b.pgf": latin_pgf()}), user_data_root=user_data)
        folder = get_font_cache_dir(user_data) / "nkltn.pgf"
        folder.unlink()
        folder.mkdir()
        (folder / "keep.txt").write_bytes(b"the user's")
        with self.assertRaisesRegex(FontImportError, "a folder that is not empty has its name; move it"):
            remove_imports(user_data_root=user_data)
        self.assertEqual((folder / "keep.txt").read_bytes(), b"the user's")
        (folder / "keep.txt").unlink()
        self.assertEqual(remove_imports(user_data_root=user_data), 0)
        self.assertFalse(folder.exists())
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "MISSING")

    def test_a_partial_removal_lists_exactly_what_stayed(self) -> None:
        fonts = {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf(), "ltn0.pgf": latin_pgf(), "ltn3.pgf": latin_pgf()}
        source = self._folder("all", fonts)
        real_replace = os.replace
        for restore in (True, False):
            with self.subTest(restore=restore):
                user_data = self.temp_path / f"ud-{restore}"
                import_fonts(source, user_data_root=user_data)
                cache = get_font_cache_dir(user_data)
                for name in ("ltn0.pgf", "ltn7.pgf"):  # The second one is in no list.
                    (cache / name).unlink(missing_ok=True)
                    (cache / name).mkdir()
                    (cache / name / "keep.txt").write_bytes(b"the user's")
                order: list[str] = []

                def replace(source, target, *, order=order, restore=restore) -> None:
                    order.append(Path(target).name)
                    if len(order) > 2 and not restore:
                        raise PermissionError(13, "held")
                    real_replace(source, target)

                with (mock.patch.object(fonts_module.os, "replace", replace),
                      mock.patch.object(fonts_module, "_sync_folder", lambda _folder, order=order: order.append("sync")),
                      self.assertRaises(FontImportError) as raised):
                    remove_imports(user_data_root=user_data, slots=["latin"])
                self.assertEqual(order, ["manifest.json", "sync", "manifest.json"])
                text = str(raised.exception)
                self.assertEqual(text.count("its manifest entry is kept"), int(restore))
                self.assertEqual("no longer lists the fonts that stayed" in text, not restore)
                listed = json.loads((cache / "manifest.json").read_text(encoding="utf-8"))
                self.assertEqual(sorted(listed["files"]), ["nkjpn.pgf"])
                self.assertEqual(sorted(listed["latin_indices"]), ["ltn0.pgf"] if restore else [])

    @unittest.skipIf(sys.platform == "win32", "Windows deletes no file that is held open")
    def test_a_lock_on_a_replaced_file_is_refused_and_let_go(self) -> None:
        cache = self.temp_path / "cache"
        cache.mkdir()
        path = cache / fonts_module.CACHE_LOCK_NAME
        real_lock = fonts_module._try_lock
        handles: list[int] = []

        def replaced(handle: int) -> None:
            handles.append(handle)
            real_lock(handle)
            path.rename(cache / "old")
            path.write_bytes(b"")

        with (mock.patch.object(fonts_module, "_try_lock", replaced),
              self.assertRaisesRegex(FontImportError, "could not be locked"), fonts_module._cache_lock(cache)):
            pass
        with self.assertRaises(OSError):
            os.fstat(handles[0])
        with fonts_module._cache_lock(cache):
            pass

    def test_a_held_cache_stops_an_import_and_a_removal(self) -> None:
        user_data = self.temp_path / "ud"
        import_fonts(self._folder("first", {"a.pgf": japanese_pgf()}), user_data_root=user_data)
        second = self._folder("second", {"b.pgf": latin_pgf()})
        cache = get_font_cache_dir(user_data)
        names = sorted(path.name for path in cache.iterdir())
        with fonts_module._cache_lock(cache):
            with self.assertRaisesRegex(FontImportError, "in use by another import.*Nothing was changed"):
                import_fonts(second, user_data_root=user_data)
            with self.assertRaisesRegex(FontImportError, "in use by another import.*Nothing was changed"):
                remove_imports(user_data_root=user_data)
            self.assertEqual(sorted(path.name for path in cache.iterdir()), names)
        import_fonts(second, user_data_root=user_data)
        self.assertEqual(remove_imports(user_data_root=user_data), 2)

    def test_a_failed_replacement_puts_the_old_manifest_back(self) -> None:
        user_data = self.temp_path / "ud"
        import_fonts(self._folder("old", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf()}), user_data_root=user_data)
        cache = get_font_cache_dir(user_data)
        before = {path.name: path.read_bytes() for path in cache.iterdir()}
        real_replace = os.replace
        calls: list[str] = []

        def refuse_second(source, target) -> None:
            calls.append(Path(target).name)
            if len(calls) == 2:
                raise PermissionError(13, "held by another program")
            real_replace(source, target)

        changed = self._folder("new", {"b.pgf": latin_strike_pgf("Nakagawa Latin New", 8 * 64)})
        with mock.patch.object(fonts_module.os, "replace", refuse_second), self.assertRaises(FontImportError):
            import_fonts(changed, user_data_root=user_data)
        self.assertEqual(calls[:2], ["manifest.json", "nkltn.pgf"])
        self.assertEqual({path.name: path.read_bytes() for path in cache.iterdir()}, before)

    def test_project_font_serves_a_slot_with_no_user_font(self) -> None:
        user_data = self.temp_path / "ud"
        project = self.temp_path / "project"
        (project / "font").mkdir(parents=True)
        (project / "font" / "nkkr.pgf").write_bytes(korean_pgf())
        states = slot_states(user_data_root=user_data, project_root=project)
        self.assertEqual(states["korean"]["source"], "project")
        self.assertIn("project font", states["korean"]["detail"])
        self.assertEqual(states["latin"]["source"], "none")
        self.assertIn("missing", states["latin"]["detail"])

    def test_remove_names_one_slot(self) -> None:
        source = self._folder("all", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf()})
        user_data = self.temp_path / "ud"
        import_fonts(source, user_data_root=user_data)
        self.assertEqual(remove_imports(user_data_root=user_data, slots=["latin"]), 1)
        states = slot_states(user_data_root=user_data)
        self.assertEqual(states["japanese"]["source"], "user")
        self.assertEqual(states["latin"]["source"], "none")
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")

    def test_remove_keeps_the_entry_of_a_slot_file_it_cannot_delete(self) -> None:
        source = self._folder("all", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf(), "c.pgf": korean_pgf()})
        user_data = self.temp_path / "ud"
        import_fonts(source, user_data_root=user_data)
        cache = get_font_cache_dir(user_data)
        manifest_path = cache / "manifest.json"
        imported = json.loads(manifest_path.read_text(encoding="utf-8"))["files"]
        # A non-empty directory at the Latin slot's file name cannot be deleted as a file.
        (cache / "nkltn.pgf").unlink()
        (cache / "nkltn.pgf").mkdir()
        (cache / "nkltn.pgf" / "keep.txt").write_bytes(b"not a font")

        # The failing slot is named first: the healthy slot after it is still removed.
        with self.assertRaisesRegex(FontImportError, r"Latin font file nkltn\.pgf could not be removed") as raised:
            remove_imports(user_data_root=user_data, slots=["latin", "japanese"])
        self.assertIn("Removed 1 other imported font file(s).", str(raised.exception))
        self.assertIn("nkltn.pgf could not be removed", str(raised.exception))
        self.assertIn("; its manifest entry is kept.", str(raised.exception))
        self.assertFalse((cache / "nkjpn.pgf").exists())
        self.assertEqual((cache / "nkltn.pgf" / "keep.txt").read_bytes(), b"not a font")
        self.assertTrue((cache / "nkkr.pgf").is_file())
        files = json.loads(manifest_path.read_text(encoding="utf-8"))["files"]
        self.assertEqual(sorted(files), ["nkkr.pgf", "nkltn.pgf"])
        self.assertEqual(files["nkltn.pgf"], imported["nkltn.pgf"])
        self.assertEqual(files["nkkr.pgf"], imported["nkkr.pgf"])

        # A slot named twice (`--slot latin --slot latin`) is processed and reported once.
        with self.assertRaises(FontImportError) as twice:
            remove_imports(user_data_root=user_data, slots=["latin", "latin"])
        self.assertEqual(str(twice.exception).count("could not be removed"), 1)

        # Naming only the failing slot drops no entry, so the manifest is not rewritten: a
        # rewrite would replace this import_time. The command reports the slot and exits 1.
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest["import_time"] = "2000-01-01T00:00:00Z"
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        before = manifest_path.read_bytes()
        res = self._cli("remove", "--slot", "latin", "--user-data-root", str(user_data))
        self.assertEqual(res.returncode, 1, res.stdout)
        self.assertIn("Font remove error: The Latin font file nkltn.pgf could not be removed", res.stderr)
        self.assertEqual(res.stdout, "")
        self.assertEqual(manifest_path.read_bytes(), before)

    def test_remove_keeps_an_unusable_manifest_while_a_named_file_stays(self) -> None:
        source = self._folder("all", {"a.pgf": japanese_pgf(), "b.pgf": latin_pgf(), "c.pgf": korean_pgf()})
        user_data = self.temp_path / "ud"
        import_fonts(source, user_data_root=user_data)
        cache = get_font_cache_dir(user_data)
        manifest_path = cache / "manifest.json"
        manifest_path.write_text("not json\n", encoding="utf-8")
        (cache / "nkltn.pgf").unlink()
        (cache / "nkltn.pgf").mkdir()
        (cache / "nkltn.pgf" / "keep.txt").write_bytes(b"not a font")

        # nk_font_remove_imports removes an unusable manifest only when no named file stayed;
        # with the Latin directory still there it is left in place, since its entries cannot
        # be rewritten faithfully. No entry was loaded, so no "entry is kept" clause.
        with self.assertRaisesRegex(FontImportError, r"nkltn\.pgf could not be removed") as raised:
            remove_imports(user_data_root=user_data, slots=["latin", "japanese"])
        self.assertNotIn("entry is kept", str(raised.exception))
        self.assertEqual(manifest_path.read_text(encoding="utf-8"), "not json\n")
        self.assertFalse((cache / "nkjpn.pgf").exists())
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "INVALID")

        # Once every named file is gone the unusable manifest goes too, as before.
        (cache / "nkltn.pgf" / "keep.txt").unlink()
        (cache / "nkltn.pgf").rmdir()
        self.assertEqual(remove_imports(user_data_root=user_data, slots=["korean"]), 1)
        self.assertFalse(manifest_path.exists())

    def test_remove_through_a_non_directory_cache_path_counts_as_absent(self) -> None:
        user_data = self.temp_path / "ud"
        cache = get_font_cache_dir(user_data)
        cache.parent.mkdir(parents=True)
        cache.write_bytes(b"not a directory")
        # A slot path through a regular file is ENOTDIR on POSIX and not-found on Windows;
        # both mean no slot file is there, so nothing is reported and the file is untouched.
        self.assertEqual(remove_imports(user_data_root=user_data), 0)
        self.assertEqual(cache.read_bytes(), b"not a directory")

    def test_malformed_or_old_manifest_is_invalid(self) -> None:
        user_data = self.temp_path / "ud"
        cache = get_font_cache_dir(user_data)
        cache.mkdir(parents=True)
        (cache / "manifest.json").write_text("{invalid json", encoding="utf-8")
        status, message = inspect_font_cache(user_data_root=user_data)
        self.assertEqual(status, "INVALID")
        self.assertIn("remove the imported fonts, then import them again", message)
        (cache / "manifest.json").write_text(json.dumps({"schema_version": 1, "files": {}}), encoding="utf-8")
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "INVALID")
        (cache / "manifest.json").write_text(json.dumps({
            "schema_version": 2,
            "files": {"nkjpn.pgf": {"slot": "japanese", "size": 10, "sha256": "0" * 64, "source": "user"}},
        }), encoding="utf-8")
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "INVALID")

    def test_manifest_accepts_native_byte_limit_and_recovers_after_replacement(self) -> None:
        user_data = self.temp_path / "ud_manifest_limit"
        manifest = get_font_cache_dir(user_data) / "manifest.json"
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "MISSING")
        folder = self._folder("manifest_limit", {"ltn0.pgf": latin_pgf()})
        import_fonts(folder, user_data_root=user_data)
        original = manifest.read_bytes()
        at_limit = original.ljust(1024 * 1024, b" ")
        manifest.write_bytes(at_limit)
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")

        manifest.write_bytes(at_limit + b" ")
        status, message = inspect_font_cache(user_data_root=user_data)
        self.assertEqual(status, "INVALID")
        self.assertIn("larger than 1 MiB", message)
        self.assertIn("remove the imported fonts, then import them again", message)
        self.assertIsNone(resolve_font_directory(user_data_root=user_data))

        replacement = manifest.with_suffix(".replacement")
        replacement.write_bytes(original)
        replacement.replace(manifest)
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")

    def test_manifest_reads_only_the_byte_budget_and_skips_json_over_limit(self) -> None:
        cache = self.temp_path / "cache_manifest_limit"
        cache.mkdir()
        manifest = cache / "manifest.json"
        payload = b'{"schema_version":2,"files":{}}'
        manifest.write_bytes(payload)
        limit = len(payload)
        # Simulate a stream longer than the initial on-disk size seen by the cache.
        opened = mock.mock_open(read_data=payload + b" ")
        with (
            mock.patch.object(fonts_module, "MANIFEST_MAX_BYTES", limit, create=True),
            mock.patch.object(Path, "open", opened),
            mock.patch.object(fonts_module.json, "loads") as parse,
        ):
            status, _message = inspect_font_cache(cache_dir=cache)
        self.assertEqual(status, "INVALID")
        opened.assert_called_once_with("rb")
        opened.return_value.read.assert_called_once_with(limit + 1)
        parse.assert_not_called()

    def test_duplicate_manifest_key_is_malformed_like_the_c_reader(self) -> None:
        # The C reader (nk_json.c parse_object) refuses a repeated key at any depth, so the manifest
        # is malformed and the cache is not used. json.loads would keep the last value instead.
        user_data = self.temp_path / "ud_dup_key"
        cache = get_font_cache_dir(user_data)
        cache.mkdir(parents=True)
        pgf = latin_pgf()
        (cache / "nkltn.pgf").write_bytes(pgf)
        good = hashlib.sha256(pgf).hexdigest()
        # The last sha256 matches the file, so only the duplicate-key rule makes this manifest invalid.
        nested = ('{"schema_version": 2, "files": {"nkltn.pgf": {"slot": "latin", "size": %d, '
                  '"sha256": "%s", "sha256": "%s", "source": "user"}}}' % (len(pgf), "0" * 64, good))
        top_level = ('{"schema_version": 2, "schema_version": 2, "files": {"nkltn.pgf": '
                     '{"slot": "latin", "size": %d, "sha256": "%s", "source": "user"}}}' % (len(pgf), good))
        for name, text in (("nested", nested), ("top_level", top_level)):
            with self.subTest(shape=name):
                (cache / "manifest.json").write_text(text, encoding="utf-8")
                status, message = inspect_font_cache(user_data_root=user_data)
                self.assertEqual(status, "INVALID")
                self.assertIn("malformed", message)
                self.assertIsNone(resolve_font_directory(user_data_root=user_data))
        control = ('{"schema_version": 2, "files": {"nkltn.pgf": {"slot": "latin", "size": %d, '
                   '"sha256": "%s", "source": "user"}}}' % (len(pgf), good))
        (cache / "manifest.json").write_text(control, encoding="utf-8")
        self.assertEqual(inspect_font_cache(user_data_root=user_data)[0], "OK")

    def test_empty_folder_is_refused(self) -> None:
        empty = self._folder("empty", {})
        with self.assertRaisesRegex(FontImportError, "No .pgf files"):
            import_fonts(empty, user_data_root=self.temp_path / "ud")

    # The command line ------------------------------------------------------------------------

    def _cli(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "fonts", *args],
            capture_output=True,
            text=True,
            cwd=ROOT,
            check=False,
        )

    def test_cli_import_status_and_remove(self) -> None:
        source = self._folder("cli_dump", {"one.pgf": latin_pgf(), "two.pgf": japanese_pgf()})
        user_data = self.temp_path / "cli_user_data"
        res = self._cli("import", str(source), "--user-data-root", str(user_data), "--json")
        self.assertEqual(res.returncode, 0, res.stderr)
        data = json.loads(res.stdout)
        self.assertEqual(data["status"], "OK")
        self.assertEqual(data["imported_count"], 2)
        self.assertIn("nkltn.pgf", data["files"])

        status = self._cli("status", "--user-data-root", str(user_data), "--project-root", str(self.temp_path), "--json")
        self.assertEqual(status.returncode, 0, status.stderr)
        states = json.loads(status.stdout)
        self.assertEqual(states["japanese"]["source"], "user")
        self.assertEqual(states["korean"]["source"], "none")

        removed = self._cli("remove", "--all", "--user-data-root", str(user_data))
        self.assertEqual(removed.returncode, 0, removed.stderr)
        self.assertIn("Removed 2 imported font file(s).", removed.stdout)

    def test_cli_refuses_a_user_data_root_inside_the_checkout(self) -> None:
        """The user's console fonts are never written where they could be committed."""
        source = self._folder("cli_inside", {"one.pgf": latin_pgf()})
        # A path that does not exist yet: the refusal comes before anything is created, so
        # the test creates nothing in the checkout and has nothing there to clean up.
        inside = ROOT / "build" / f"font-guard-{os.getpid()}-{self.temp_path.name}"
        self.assertFalse(inside.exists())
        for args in (("import", str(source)), ("status",), ("remove", "--all")):
            with self.subTest(command=args[0]):
                res = self._cli(*args, "--user-data-root", str(inside))
                self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
                self.assertIn("outside the repository", res.stderr)
                self.assertFalse(inside.exists(), "a font command wrote inside the checkout")

    def test_cli_import_choose_and_refusal(self) -> None:
        dupes = self._folder("cli_dupes", {"x.pgf": latin_pgf(), "y.pgf": latin_pgf()})
        user_data = self.temp_path / "cli_user_data"
        bad_choice = self._cli("import", str(dupes), "--user-data-root", str(user_data),
                               "--choose", "latin=nope.pgf")
        self.assertEqual(bad_choice.returncode, 1)
        self.assertIn("Font import error", bad_choice.stderr)
        chosen = self._cli("import", str(dupes), "--user-data-root", str(user_data),
                           "--choose", "latin=y.pgf")
        self.assertEqual(chosen.returncode, 0, chosen.stderr)
        bad = self._folder("cli_bad", {"junk.pgf": b"not a valid font"})
        res = self._cli("import", str(bad), "--user-data-root", str(self.temp_path / "other"))
        self.assertEqual(res.returncode, 1)
        self.assertIn("Font import error", res.stderr)

    # Replacement fonts ---------------------------------------------------------------------------

    def _psp_set(self, prefix: str) -> dict:
        """All 18 PSP font files (jpn0, kr0, ltn0..ltn15), every font name starting `prefix`."""
        files = {
            "jpn0.pgf": build_pgf([_glyph(0x41), _glyph(0x3042)], font_name=f"{prefix}Japanese"),
            "kr0.pgf": build_pgf([_glyph(0x41), _glyph(0xAC00)], font_name=f"{prefix}Korean"),
        }
        for index, name in enumerate(LATIN_INDEX_FILES):
            files[name] = latin_strike_pgf(f"{prefix}Latin {index}", (7 + index) * 64)
        return files

    def test_project_stand_in_name_marks_a_replacement_and_an_ordinary_font_does_not(self) -> None:
        stand_in = build_pgf([_glyph(0x41), _glyph(0x61)], font_name="Nakagawa Open Latin")
        self.assertTrue(is_replacement_font(stand_in))
        self.assertTrue(validate_pgf_data(stand_in)["replacement"])
        self.assertEqual(validate_pgf_data(stand_in)["slot"], "latin")
        for ordinary in (latin_pgf(), japanese_pgf(), korean_pgf(),
                         build_pgf([_glyph(0x41), _glyph(0x61)], font_name="Nakagawa Openly"),
                         build_pgf([_glyph(0x41), _glyph(0x61)], font_name="Nakagawa Ope")):
            self.assertFalse(is_replacement_font(ordinary))
            self.assertFalse(validate_pgf_data(ordinary)["replacement"])
        # The name is read where the header holds it, not anywhere in the file.
        self.assertEqual(stand_in[FONT_NAME_OFFSET:FONT_NAME_OFFSET + len(PROJECT_STANDIN_NAME_PREFIX)],
                         PROJECT_STANDIN_NAME_PREFIX)
        self.assertLessEqual(len(PROJECT_STANDIN_NAME_PREFIX), FONT_NAME_SIZE)
        self.assertFalse(is_replacement_font(b"\0" * FONT_NAME_OFFSET + b"Nakagawa Open"))

    def test_the_project_converter_stand_in_is_a_replacement(self) -> None:
        """tools/ttf2pgf.py, which builds the project's own stand-ins (mk/housekeeping.mk), names
        them so they are recognised: the pinned open fixture font, converted, is a replacement."""
        import ttf2pgf

        fixture = ROOT / "tests" / "fixtures" / "fonts" / "gudea"
        data = (fixture / "Gudea-Regular.ttf").read_bytes()
        pin = ttf2pgf.load_pin(fixture / "PIN.json", data)
        converted = ttf2pgf.convert(data, input_path="Gudea-Regular.ttf",
                                    output_path="nkltn.pgf", codes=(0x20, 0x7E), pin=pin)
        self.assertTrue(ttf2pgf.DEFAULT_FONT_NAME.encode("ascii").startswith(
            PROJECT_STANDIN_NAME_PREFIX))
        info = validate_pgf_data(converted.image, "nkltn.pgf")
        self.assertEqual(info["slot"], "latin")
        self.assertTrue(info["replacement"])

    def test_known_replacement_digests_are_well_formed(self) -> None:
        self.assertGreater(len(KNOWN_REPLACEMENT_SHA256), 0)
        for digest in KNOWN_REPLACEMENT_SHA256:
            self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_a_known_replacement_file_is_recognised_by_its_exact_bytes(self) -> None:
        image = build_pgf([_glyph(0x41), _glyph(0x3042)], font_name="Some Replacement Font")
        digest = hashlib.sha256(image).hexdigest()
        self.assertFalse(is_replacement_font(image))
        with mock.patch.object(fonts_module, "KNOWN_REPLACEMENT_SHA256", frozenset({digest})):
            self.assertTrue(is_replacement_font(image))
            self.assertTrue(is_replacement_font(image, digest))
            changed = bytearray(image)
            changed[-1] ^= 1
            self.assertFalse(is_replacement_font(bytes(changed)))

    def test_importing_only_replacements_counts_no_psp_fonts(self) -> None:
        user_data = self.temp_path / "ud"
        source = self._folder("replacements", self._psp_set("Nakagawa Open "))
        result = import_fonts(source, user_data_root=user_data)
        self.assertEqual(result["imported_count"], 18)
        self.assertEqual(result["replacement_count"], 18)
        for outcome in result["outcomes"]:
            self.assertTrue(outcome["replacement"], outcome["name"])
            self.assertTrue(outcome["detail"].endswith(f"({REPLACEMENT_NOTE})"), outcome["detail"])
        slots = slot_states(user_data_root=user_data)
        latin = latin_index_states(user_data_root=user_data)
        self.assertEqual(slots["japanese"]["source"], "user")
        self.assertTrue(slots["japanese"]["replacement"])
        self.assertEqual(slots["japanese"]["detail"], "Japanese: a replacement font.")
        self.assertEqual(latin[0]["detail"], "L1 replacement ltn0.pgf")
        self.assertTrue(all(state["replacement"] for state in latin))
        self.assertEqual(own_font_count(slots, latin), 0)

        # The same set as the user's own fonts: all 18 count.
        own_data = self.temp_path / "own"
        import_fonts(self._folder("own", self._psp_set("Nakagawa Test ")), user_data_root=own_data)
        own_slots = slot_states(user_data_root=own_data)
        own_latin = latin_index_states(user_data_root=own_data)
        self.assertEqual(own_font_count(own_slots, own_latin), 18)
        self.assertEqual(own_slots["japanese"]["detail"], "Japanese: your imported font.")
        self.assertEqual(own_latin[0]["detail"], "L1 exact ltn0.pgf")

    def test_a_font_changed_at_the_same_size_is_read_again(self) -> None:
        """The verdict kept for a file goes with its time too: other bytes of the same size,
        written later, are read again without anyone forgetting the first ones."""
        fonts_module._inspect_file_cached.cache_clear()
        self.addCleanup(fonts_module._inspect_file_cached.cache_clear)
        font = self.temp_path / "jpn0.pgf"
        whole = self._psp_set("Nakagawa Test ")["jpn0.pgf"]
        font.write_bytes(whole)
        os.utime(font, ns=(1_700_000_000_000_000_000,) * 2)
        first = fonts_module._inspect_path(font)
        font.write_bytes(bytes(len(whole)))
        os.utime(font, ns=(1_700_000_001_000_000_000,) * 2)
        self.assertEqual(font.stat().st_size, len(whole))
        second = fonts_module._inspect_path(font)
        self.assertNotEqual(first, second)
        self.assertEqual(second, fonts_module._inspect(bytes(len(whole))))

    def test_a_replacement_digest_imports_as_a_stand_in(self) -> None:
        """The digest list reaches the import and the status exactly as the name rule does."""
        files = self._psp_set("Nakagawa Test ")
        digest = hashlib.sha256(files["jpn0.pgf"]).hexdigest()
        fonts_module._inspect_file_cached.cache_clear()
        with mock.patch.object(fonts_module, "KNOWN_REPLACEMENT_SHA256", frozenset({digest})):
            user_data = self.temp_path / "ud"
            result = import_fonts(self._folder("mixed", files), user_data_root=user_data)
            self.assertEqual(result["replacement_count"], 1)
            slots = slot_states(user_data_root=user_data)
            latin = latin_index_states(user_data_root=user_data)
            self.assertTrue(slots["japanese"]["replacement"])
            self.assertFalse(slots["korean"]["replacement"])
            self.assertEqual(own_font_count(slots, latin), 17)
        fonts_module._inspect_file_cached.cache_clear()

    def test_cli_status_and_import_name_replacement_fonts(self) -> None:
        user_data = self.temp_path / "cli_replacements"
        source = self._folder("cli_replacements_src", {
            "jpn0.pgf": build_pgf([_glyph(0x41), _glyph(0x3042)],
                                  font_name="Nakagawa Open Japanese"),
            "kr0.pgf": korean_pgf(),
        })
        res = self._cli("import", str(source), "--user-data-root", str(user_data))
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("1 of them are replacement fonts, not your PSP's own", res.stdout)
        self.assertIn(f"({REPLACEMENT_NOTE})", res.stdout)
        status = self._cli("status", "--user-data-root", str(user_data),
                           "--project-root", str(self.temp_path), "--json")
        self.assertEqual(status.returncode, 0, status.stderr)
        data = json.loads(status.stdout)
        self.assertEqual(data["own_font_count"], 1)
        self.assertTrue(data["japanese"]["replacement"])
        text = self._cli("status", "--user-data-root", str(user_data),
                         "--project-root", str(self.temp_path))
        self.assertEqual(text.returncode, 0, text.stderr)
        self.assertIn("Japanese: a replacement font.", text.stdout)
        self.assertIn("1 of the 18 PSP fonts are your PSP's own", text.stdout)

    def test_c_reader_holds_the_same_replacement_rule(self) -> None:
        """src/core/nk_font.c applies the same rule to the same bytes: the same name prefix at
        the same offset, the same digests, the same words."""
        source = (ROOT / "src" / "core" / "nk_font.c").read_text(encoding="utf-8")
        header = (ROOT / "src" / "core" / "nk_font.h").read_text(encoding="utf-8")
        table = re.search(r"kKnownReplacementSha256\[\] = \{(.*?)\n\};", source, re.S)
        self.assertIsNotNone(table)
        assert table is not None
        c_digests = re.findall(r'"([0-9a-f]{64})"', table.group(1))
        self.assertEqual(len(c_digests), len(set(c_digests)), "a digest is listed twice")
        self.assertEqual(set(c_digests), set(KNOWN_REPLACEMENT_SHA256))
        prefix = re.search(r'kProjectStandInNamePrefix\[\] = "([^"]*)";', source)
        self.assertIsNotNone(prefix)
        assert prefix is not None
        self.assertEqual(prefix.group(1).encode("ascii"), PROJECT_STANDIN_NAME_PREFIX)
        self.assertIn(f"#define NK_FONT_NAME_OFFSET 0x{FONT_NAME_OFFSET:x}u", source)
        self.assertIn(f"#define NK_FONT_NAME_SIZE {FONT_NAME_SIZE}u", source)
        self.assertIn(f'#define NK_FONT_REPLACEMENT_NOTE "{REPLACEMENT_NOTE}"', header)
        # The status lines say the same as slot_states and latin_index_states.
        self.assertIn('"%s: a replacement font."', source)
        self.assertIn('"L%d %s %s", index + 1, states[index].replacement ? "replacement" : "exact"',
                      source)

    # Policy and documentation ------------------------------------------------------------------

    def test_public_candidate_policy_cannot_include_user_data_fonts(self) -> None:
        """Public source candidate and policy never include user-data fonts."""
        from tools import publication_policy

        policy = publication_policy.load_policy(ROOT / "assets" / "public_source_profile.json")
        for cand in (
            "fonts/v2/manifest.json",
            "fonts/v2/nkjpn.pgf",
            "fonts/v1/manifest.json",
            "fonts/v1/jpn0.pgf",
            "fonts/manifest.json",
        ):
            res = policy.resolve(cand)
            self.assertNotEqual(res.disposition, publication_policy.INCLUDED)
            self.assertNotIn(cand, policy.include_paths)

        for cand in (
            "font/jpn0.pgf",
            "font/ltn0.pgf",
        ):
            res = policy.resolve(cand)
            self.assertEqual(res.disposition, publication_policy.EXCLUDED)

    def test_consumer_documentation_contracts(self) -> None:
        """The project description the README links to (docs/PROJECT_MODEL.md, "How it works, in brief",
        which holds the README's former fonts paragraph, #4701) and docs/SETUP.md document the import
        command, the v2 cache, and the slot status."""
        model_text = (ROOT / "docs" / "PROJECT_MODEL.md").read_text(encoding="utf-8")
        self.assertEqual(model_text.count("\n## How it works, in brief\n"), 1)
        brief_text = model_text.split("\n## How it works, in brief\n", 1)[1].split("\n## ", 1)[0]
        setup_text = (ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")

        self.assertIn("tools/nk_cli.py fonts import", brief_text)
        self.assertIn("#313", brief_text)

        self.assertIn("### System fonts", setup_text)
        self.assertIn("python tools/nk_cli.py fonts import <folder>", setup_text)
        self.assertIn("python tools/nk_cli.py fonts status", setup_text)
        self.assertIn("python tools/nk_cli.py fonts remove", setup_text)
        self.assertIn("fonts/v2", setup_text)
        self.assertNotIn("fonts/v1", setup_text)
        self.assertIn("manifest.json", setup_text)
        self.assertIn("SYSTEM_FONTS", setup_text)
        self.assertIn("#300", setup_text)
        self.assertIn("#313", setup_text)


if __name__ == "__main__":
    unittest.main()
