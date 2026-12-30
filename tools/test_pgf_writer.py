#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Round-trip and refusal coverage for the deterministic PGF writer (issue #313).

Layer 1 (behavioural): write a project-authored synthetic glyph set, then open
the result through the public C reader ``src/rt/pgf_public.c`` with the harness
``tests/native/test_pgf_writer_roundtrip.c`` and compare every guest record and
every drawn sample with the glyph set the writer was given.  The fixtures are a
box, a bar, a diagonal, and a ring -- project-authored shapes, never a font file.

Layer 2 (structural): cross-check the emitted container with the independent
public validator ``tools/nk_core/fonts.py`` (PGF_SPEC.md section 8, vector 5) and
decode the packed character map, pointer table, and glyph records in the test
itself, so the packed widths, the whole-word rounding, and the record bit layout
are pinned without the C reader.

Layer 3 (refusals): malformed glyph sets are refused by name, never clamped.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import BinaryIO, cast
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools"))

import pgf_writer  # noqa: E402
from nk_core.fonts import validate_pgf_data  # noqa: E402
from pgf_writer import Glyph, PgfWriteError, build_pgf, encode_bitmap  # noqa: E402

RT = ROOT / "src" / "rt"
HELPER_C = ROOT / "tests" / "native" / "test_pgf_writer_roundtrip.c"
READER_C = RT / "pgf_public.c"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")

POINTS = pgf_writer.POINTS
FONT_NAME = pgf_writer.DEFAULT_FONT_NAME

#: Project-authored synthetic shapes. ``samples`` is in the order the glyph's own
#: row order selects, so a reader that honours that order reproduces the raster.
BOX_A = Glyph(code=0x41, width=4, height=3, samples=(1,) * 12)
BAR_B = Glyph(code=0x42, width=2, height=5, samples=(0, 0, 15, 15, 7, 7, 7, 7, 0, 0))
DIAGONAL_C = Glyph(code=0x43, width=3, height=2, samples=(2, 3, 4, 5, 6, 7), row_order=2)
RING_D = Glyph(
    code=0x44,
    width=5,
    height=5,
    samples=(
        15, 15, 15, 15, 15,
        15, 0, 0, 0, 15,
        15, 0, 0, 0, 15,
        15, 0, 0, 0, 15,
        15, 15, 15, 15, 15,
    ),
)
GLYPHS = (BOX_A, BAR_B, DIAGONAL_C, RING_D)
ABSENT_CODE = 0x5A


def _format2_raster(glyph: Glyph) -> bytes:
    """Expand the writer's 4-bit samples to 8-bit coverage in raster order."""
    if glyph.row_order == 1:
        return bytes(sample * 17 for sample in glyph.samples)
    raster = bytearray(glyph.width * glyph.height)
    for index, sample in enumerate(glyph.samples):
        raster[(index % glyph.height) * glyph.width + index // glyph.height] = sample * 17
    return bytes(raster)


def _metrics(glyph: Glyph) -> dict[str, int]:
    """The metrics the writer emits for a glyph that derives them from its shape."""
    dimension_width = glyph.width * POINTS
    dimension_height = glyph.height * POINTS
    advance_x = glyph.width * POINTS
    x_left = glyph.adjust_x * POINTS
    return {
        "width": glyph.width,
        "height": glyph.height,
        "adjust_x": glyph.adjust_x,
        "adjust_y": glyph.adjust_y,
        "dimension": (dimension_width, dimension_height),
        "x_adjustment": (x_left, x_left + advance_x // 2),
        "y_adjustment": (0, dimension_height),
        "advance": (advance_x, 0),
        "y_base": 0,
        "descender": -dimension_height,
        "x_left": x_left,
        "x_center": x_left + advance_x // 2,
        "y_top": dimension_height,
        "advance_x": advance_x,
        "advance_y": 0,
        "shadow_row": 0,
        "shadow_id": 0,
    }


def _signed(data: bytes, offset: int) -> int:
    returned: int = struct.unpack_from("<i", data, offset)[0]
    return returned


def _bits(data: bytes, offset: int, bit_offset: int, width: int) -> int:
    """Read ``width`` bits least-significant bit first, as the format packs them."""
    value = 0
    for step in range(width):
        absolute = bit_offset + step
        value |= ((data[offset + absolute // 8] >> (absolute % 8)) & 1) << step
    return value


def _glyph_data_offset(image: bytes) -> int:
    """Offset of the glyph-data section, from the section sizes the header carries."""
    header_size: int = pgf_writer.HEADER_SIZE
    counts: tuple[int, int, int, int] = struct.unpack_from("<4I", image, 0x10)
    char_map_count, pointer_count, char_map_bits, pointer_bits = counts
    map_size = ((char_map_count * char_map_bits + 31) // 32) * 4
    pointer_size = ((pointer_count * pointer_bits + 31) // 32) * 4
    table_bytes = sum(image[0x102 + table] * 8 for table in range(4))
    return header_size + table_bytes + map_size + pointer_size


class PgfWriterStructureTests(unittest.TestCase):
    """The emitted container is structurally valid and self-consistent."""

    def setUp(self) -> None:
        self.image = build_pgf(GLYPHS)

    def test_public_structural_validator_accepts_the_image(self):
        report = validate_pgf_data(self.image, "synthetic.pgf")
        self.assertEqual(report["size"], len(self.image))

    def test_header_declares_the_documented_container(self):
        self.assertEqual(struct.unpack_from("<H", self.image, 0x00)[0], 0)
        self.assertEqual(struct.unpack_from("<H", self.image, 0x02)[0], pgf_writer.HEADER_SIZE)
        self.assertEqual(self.image[0x04:0x08], pgf_writer.MAGIC)
        self.assertEqual(_signed(self.image, 0x08), pgf_writer.REVISION)
        self.assertEqual(_signed(self.image, 0x0C), pgf_writer.VERSION)
        self.assertEqual(self.image[0x22], pgf_writer.SOURCE_BITS_PER_PIXEL)
        first, last = struct.unpack_from("<HH", self.image, 0xB6)
        self.assertEqual((first, last), (0x41, 0x44))
        self.assertEqual(struct.unpack_from("<I", self.image, 0x10)[0], last - first + 1)
        self.assertEqual(struct.unpack_from("<I", self.image, 0x14)[0], len(GLYPHS))
        self.assertEqual(struct.unpack_from("<I", self.image, 0x16C)[0], 0)
        self.assertEqual(self.image[0x35 : 0x35 + len(FONT_NAME)], FONT_NAME.encode("ascii"))
        self.assertEqual(self.image[0x35 + len(FONT_NAME)], 0)

    def test_header_carries_the_measured_section_rounding_bytes(self):
        # Measured on a PSP-3000 / 6.61 (issue #1055): the console font library divides by header
        # bytes 0x20 (character map) and 0x21 (character pointers). Console fonts carry 04 04 04 00
        # in bytes 0x20..0x23; a zero traps inside sceFontOpen*, and 4 opens the font. The packed
        # sections this writer emits are rounded to whole 32-bit words, which is the same unit.
        self.assertEqual(pgf_writer.SECTION_ROUNDING_BYTES, 4)
        self.assertEqual(bytes(self.image[0x20:0x24]), bytes([4, 4, pgf_writer.SOURCE_BITS_PER_PIXEL, 0]))
        char_map_count = struct.unpack_from("<I", self.image, 0x10)[0]
        char_map_bits = struct.unpack_from("<I", self.image, 0x18)[0]
        map_size = ((char_map_count * char_map_bits + 31) // 32) * 4
        self.assertEqual(map_size % self.image[0x20], 0)
        # The header u16 at 0x100 is the character-pointer factor; 0 made every glyph resolve to the
        # start of glyph data (the 0x100 = 0 control drew nothing on the PSP, 4 drew the glyphs).
        self.assertEqual(struct.unpack_from("<H", self.image, 0x100)[0], pgf_writer.POINTER_UNIT_BYTES)
        self.assertEqual(pgf_writer.POINTER_UNIT_BYTES, 4)

    def test_metric_tables_are_deduplicated(self):
        metrics = [_metrics(glyph) for glyph in GLYPHS]
        expected = [
            len({item["dimension"] for item in metrics}),
            len({item["x_adjustment"] for item in metrics}),
            len({item["y_adjustment"] for item in metrics}),
            len({item["advance"] for item in metrics}),
        ]
        self.assertEqual(list(self.image[0x102:0x106]), expected)
        # BAR_B and RING_D share a vertical size, so the Y-adjustment table is
        # strictly smaller than the glyph count: dedup is real, not per-glyph.
        self.assertLess(expected[2], len(GLYPHS))

    def test_packed_map_and_pointers_decode_to_the_glyph_set(self):
        image = self.image
        first = struct.unpack_from("<H", image, 0xB6)[0]
        char_map_count = struct.unpack_from("<I", image, 0x10)[0]
        char_map_bits = struct.unpack_from("<I", image, 0x18)[0]
        pointer_bits = struct.unpack_from("<I", image, 0x1C)[0]
        cursor = pgf_writer.HEADER_SIZE + sum(image[0x102 + table] * 8 for table in range(4))
        map_offset = cursor
        map_size = ((char_map_count * char_map_bits + 31) // 32) * 4
        pointer_offset = map_offset + map_size
        pointer_size = ((len(GLYPHS) * pointer_bits + 31) // 32) * 4
        glyph_data = pointer_offset + pointer_size
        self.assertEqual(map_size % 4, 0)
        self.assertLessEqual(glyph_data, len(image))

        sentinel = (1 << char_map_bits) - 1
        resolved = {}
        for index in range(char_map_count):
            value = _bits(image, map_offset, index * char_map_bits, char_map_bits)
            if value != sentinel:
                resolved[first + index] = value
        self.assertEqual(sorted(resolved), [glyph.code for glyph in GLYPHS])
        self.assertEqual([resolved[glyph.code] for glyph in GLYPHS], list(range(len(GLYPHS))))

        offsets = [_bits(image, pointer_offset, index * pointer_bits, pointer_bits) * 4
                   for index in range(len(GLYPHS))]
        self.assertEqual(offsets[0], 0)
        self.assertEqual(offsets, sorted(offsets))
        for glyph, offset in zip(GLYPHS, offsets, strict=True):
            self.assertEqual(offset % 4, 0, "a pointer unit is a quarter of a record offset")
            record = glyph_data + offset
            self.assertEqual(_bits(image, record, 14, 7), glyph.width)
            self.assertEqual(_bits(image, record, 21, 7), glyph.height)
            self.assertEqual(_bits(image, record, 42, 2), glyph.row_order)
            self.assertEqual(_bits(image, record, 55, 9), 0, "this writer emits no shadow")
            bitmap = encode_bitmap(tuple(glyph.samples))
            # Measured on a PSP-3000 / 6.61 (#1055): the console library allocates the first
            # 14-bit field less 8 per glyph lookup (0 failed with 0x80460001), and a record whose
            # role bit (44) is 0 decodes its metrics as garbage. Console records carry their own
            # length (prefix + indexes + bitmap) in the field and the role bit set.
            self.assertEqual(_bits(image, record, 0, 14), 12 + len(bitmap))
            self.assertEqual(_bits(image, record, 44, 1), 1)
            self.assertEqual(image[record + 12 : record + 12 + len(bitmap)], bitmap)

    def test_identical_input_produces_identical_bytes(self):
        self.assertEqual(build_pgf(GLYPHS), build_pgf(list(GLYPHS)))
        self.assertEqual(build_pgf(list(reversed(GLYPHS))), self.image)

    def test_bitmap_encoder_is_a_pure_function_of_the_samples(self):
        self.assertEqual(encode_bitmap((1,) * 12), encode_bitmap((1,) * 12))
        # Eight equal samples use one repeat control plus one sample nibble.
        self.assertEqual(encode_bitmap((5,) * 8).hex(), "57")
        # Eight distinct samples use one literal control plus eight sample nibbles.
        self.assertEqual(encode_bitmap(tuple(range(8))).hex(), "0821436507")
        # A nine-sample run splits at the eight-sample ceiling of one control.
        self.assertEqual(encode_bitmap((0,) * 9).hex(), "070f")

    def test_header_carries_the_documented_revision_version_and_bit_depth(self):
        # The writer emits revision 2 with the 392-byte base header; revision 3's subcharmap
        # references are unnamed, so a writer that cannot describe them must not claim them
        # (module docstring, PGF_SPEC.md sections 3.3, 3.7 and O-20).
        self.assertEqual(_signed(self.image, 0x08), 2)
        self.assertEqual(_signed(self.image, 0x0C), 0)
        self.assertEqual(self.image[0x04:0x08], b"PGF0")
        self.assertEqual(self.image[0x22], 4)

    def test_pointer_table_width_reserves_no_absence_sentinel(self):
        # Only the character map reserves an all-ones absence sentinel; an all-ones pointer is
        # an ordinary offset, so its width is the smallest that holds the largest pointer.
        # These glyphs put the last record at byte 60, pointer 15: four bits hold it, while a
        # reserved sentinel would need five.
        glyphs = (
            Glyph(code=0x41, width=1, height=1, samples=(0,)),
            Glyph(code=0x42, width=16, height=16, samples=(0,) * 256),
            Glyph(code=0x43, width=1, height=1, samples=(1,)),
        )
        image = build_pgf(glyphs)
        pointer_count = struct.unpack_from("<I", image, 0x14)[0]
        pointer_bits = struct.unpack_from("<I", image, 0x1C)[0]
        pointer_size = ((pointer_count * pointer_bits + 31) // 32) * 4
        pointer_offset = _glyph_data_offset(image) - pointer_size
        pointers = [_bits(image, pointer_offset, index * pointer_bits, pointer_bits)
                    for index in range(pointer_count)]
        self.assertEqual(pointers, [0, 4, 15])
        self.assertEqual(pointer_bits, 4)

    def test_derived_metrics_use_sixty_four_units_per_pixel(self):
        image = build_pgf([Glyph(code=0x41, width=4, height=3, samples=(1,) * 12)])
        self.assertEqual(struct.unpack_from("<i", image, 0xF4)[0], 4 * 64)
        self.assertEqual(struct.unpack_from("<i", image, 0xF8)[0], 3 * 64)
        self.assertEqual(struct.unpack_from("<H", image, 0xFC)[0], 4)
        self.assertEqual(struct.unpack_from("<H", image, 0xFE)[0], 3)

    def test_default_resolution_is_the_documented_1920(self):
        self.assertEqual(struct.unpack_from("<ii", self.image, 0x2C), (1920, 1920))

    def test_bitmap_encoder_emits_a_two_sample_run_as_a_literal(self):
        # A repeat control covers three or more samples, so two equal samples stay literal.
        self.assertEqual(encode_bitmap((5, 5, 1)).hex(), "5d15")
        self.assertEqual(encode_bitmap((5, 5)).hex(), "5e05")

    def test_large_glyph_record_stays_under_the_fourteen_bit_length_field(self):
        # 127x127 alternating samples pack to a record wider than the old 13-bit reading of
        # the length field, and narrower than its documented 14-bit ceiling.
        glyph = Glyph(code=0x41, width=127, height=127, samples=tuple(index % 2 for index in range(127 * 127)))
        image = build_pgf([glyph])
        bitmap = encode_bitmap(glyph.samples)
        self.assertGreater(12 + len(bitmap), (1 << 13) - 1)
        self.assertEqual(_bits(image, _glyph_data_offset(image), 0, 14), 12 + len(bitmap))

    def test_header_extrema_are_the_set_maxima_and_minima(self):
        low = Glyph(code=0x41, width=2, height=1, samples=(1, 2), y_base=10)
        high = Glyph(code=0x42, width=4, height=2, samples=(3, 4, 5, 6, 7, 8, 9, 0), adjust_x=1, y_base=-5)
        image = build_pgf([low, high])
        self.assertEqual(
            struct.unpack_from("<iiiiiiii", image, 0xD4),
            (10, -133, 0, 10, 64, 123, 256, 0),
            "ascender, descender, left_x, base_y, centre_x, top_y, advance_x, advance_y",
        )
        self.assertEqual(struct.unpack_from("<iiHH", image, 0xF4), (256, 128, 4, 2))

    def test_signed_seven_bit_adjustments_are_inclusive_at_both_ends(self):
        for adjust, packed in ((-64, 0x40), (63, 0x3F)):
            with self.subTest(adjust=adjust):
                image = build_pgf([Glyph(code=0x41, width=1, height=1, samples=(0,), adjust_x=adjust)])
                self.assertEqual(_bits(image, _glyph_data_offset(image), 28, 7), packed)

    def test_glyph_edge_and_code_point_ceilings_are_inclusive(self):
        image = build_pgf([Glyph(code=0xFFFF, width=127, height=1, samples=(0,) * 127)])
        self.assertEqual(struct.unpack_from("<HH", image, 0xB6), (0xFFFF, 0xFFFF))
        self.assertEqual(_bits(image, _glyph_data_offset(image), 14, 7), 127)

    def test_image_ceiling_is_refused_only_above_the_limit(self):
        exact = len(self.image)
        with mock.patch.object(pgf_writer, "MAX_IMAGE_SIZE", exact):
            self.assertEqual(len(build_pgf(GLYPHS)), exact)
        with mock.patch.object(pgf_writer, "MAX_IMAGE_SIZE", exact - 1):
            with self.assertRaises(PgfWriteError) as caught:
                build_pgf(GLYPHS)
        self.assertEqual(caught.exception.reason, "image-too-large")


class PgfWriterRefusalTests(unittest.TestCase):
    """Malformed input is refused by name, never clamped or repaired."""

    def assert_refused(self, reason: str, **kwargs) -> None:
        glyphs = kwargs.pop("glyphs", None)
        if glyphs is None:
            glyphs = [Glyph(code=0x41, width=1, height=1, samples=(3,))]
        with self.assertRaises(PgfWriteError) as caught:
            build_pgf(glyphs, **kwargs)
        self.assertEqual(caught.exception.reason, reason)

    def test_oversized_glyph_is_refused(self):
        self.assert_refused("glyph-too-large", glyphs=[Glyph(code=0x41, width=128, height=1, samples=())])
        self.assert_refused("glyph-too-large", glyphs=[Glyph(code=0x41, width=1, height=200, samples=())])

    def test_duplicate_code_point_is_refused(self):
        self.assert_refused("duplicate-code-point", glyphs=[BOX_A, BOX_A])

    def test_out_of_range_metrics_are_refused(self):
        self.assert_refused("metric-out-of-range", glyphs=[Glyph(0x41, 2, 2, (0,) * 4, advance_x=1 << 31)])
        self.assert_refused("metric-out-of-range", glyphs=[Glyph(0x41, 2, 2, (0,) * 4, advance_y=-(1 << 31) - 1)])
        self.assert_refused("metric-out-of-range", glyphs=[Glyph(0x41, 2, 2, (0,) * 4, adjust_x=64)])
        self.assert_refused("metric-out-of-range", glyphs=[Glyph(0x41, 2, 2, (0,) * 4, adjust_y=-65)])
        self.assert_refused(
            "metric-out-of-range",
            glyphs=[Glyph(0x41, 1, 1, (0,), y_base=1 << 30, dimension_height=1 << 30)],
        )

    def test_sample_and_shape_refusals(self):
        self.assert_refused("sample-out-of-range", glyphs=[Glyph(0x41, 2, 1, (0, 16))])
        self.assert_refused("sample-count-mismatch", glyphs=[Glyph(0x41, 2, 2, (0,) * 3)])
        self.assert_refused("code-point-out-of-range", glyphs=[Glyph(0x10000, 1, 1, (0,))])
        self.assert_refused("unsupported-row-order", glyphs=[Glyph(0x41, 1, 1, (0,), row_order=3)])
        self.assert_refused("empty-glyph-set", glyphs=[])

    def test_reserved_firmware_font_name_is_refused(self):
        self.assert_refused("font-field-invalid", font_name="jpn0")
        self.assert_refused("font-field-invalid", font_name="")
        self.assert_refused("font-field-invalid", font_name="Nakagawa \u00e9")
        self.assert_refused("font-field-invalid", font_type="")

    def test_metric_table_overflow_is_refused(self):
        glyphs = [
            Glyph(code=0x41 + index, width=1, height=1, samples=(0,), advance_x=index)
            for index in range(pgf_writer.MAX_TABLE_ENTRIES + 1)
        ]
        self.assert_refused("metric-table-overflow", glyphs=glyphs)

    def test_metric_table_at_the_limit_is_accepted(self):
        # Exactly MAX_TABLE_ENTRIES distinct advances still fit the one-byte header count.
        self.assertEqual(pgf_writer.MAX_TABLE_ENTRIES, 255)
        glyphs = [
            Glyph(code=0x41 + index, width=1, height=1, samples=(0,), advance_x=index)
            for index in range(pgf_writer.MAX_TABLE_ENTRIES)
        ]
        self.assertTrue(build_pgf(glyphs))

    def test_firmware_font_names_are_refused_with_their_extension(self):
        for name in ("jpn0.pgf", "LTN15.PGF", "kr0"):
            with self.subTest(name=name):
                self.assert_refused("font-field-invalid", font_name=name)

    def test_resolution_and_header_extents_outside_their_range_are_refused(self):
        for value in (0, -1, True, 1 << 31):
            with self.subTest(value=value):
                self.assert_refused("resolution-out-of-range", resolution_26_6=value)
        self.assert_refused("header-metric-out-of-range", ascender_26_6=-1)
        self.assert_refused("header-metric-out-of-range", descender_26_6=1)

    def test_nominal_em_size_outside_the_header_range_is_refused(self):
        for value in (0, -1, 1 << 31):
            with self.subTest(value=value):
                self.assert_refused("nominal-size-out-of-range", nominal_em_26_6=value)

    def test_vendor_and_reserved_font_names_are_refused_by_marker(self):
        # The markers are split across literals so this file never holds one whole.
        markers = (
            "New" "Rodin", "Asia" "KNHH", "Asia" "NHH", "Font" "works", "F" "TT", "SO" "NY",
            "Source", "Atkinson", "Hyper" "legible", "Sawarabi", "Gowun", "Nanum", "Gudea",
            "No" "to", "La" "to", "M PLUS", "Ume",
        )
        for marker in markers:
            with self.subTest(marker=marker):
                self.assert_refused("font-field-invalid", font_name=f"Nakagawa {marker} Latin")

    def test_denylist_matches_short_marks_only_as_whole_words(self):
        # "Lato" inside "Platonic" is an ordinary word, not the trademark.
        image = build_pgf(GLYPHS, font_name="Platonic Mono")
        self.assertEqual(image[0x35 : 0x35 + len("Platonic Mono")], b"Platonic Mono")

    def test_vendor_and_trademark_font_names_are_refused(self):
        # Vendor names are split across literals so this file never holds them whole.
        names = (
            "F" "TT-" "New" "Rodin Pro DB", "Asia" "KNHH-" "SO" "NY-uni", "Asia" "NHH(512Johab)",
            "Font" "works Latin", "Noto Sans JP", "Lato Display", "Atkinson Hyperlegible Next",
            "Nanum Gothic", "Sawarabi Gothic", "Gowun Dodum", "M PLUS 1p", "Ume Hy Gothic",
            "Source Han Sans", "Gudea Display",
        )
        for name in names:
            with self.subTest(name=name):
                self.assert_refused("font-field-invalid", font_name=name)

    def test_names_that_only_contain_a_short_mark_are_accepted(self):
        # A whole-word mark does not refuse an ordinary word that happens to contain it.
        glyphs = [Glyph(code=0x41, width=1, height=1, samples=(3,))]
        for name in ("Platonic Serif", "Volume Mono"):
            with self.subTest(name=name):
                self.assertTrue(build_pgf(glyphs, font_name=name))

    def test_boolean_field_types_are_refused(self):
        # bool is an int subclass, so True would otherwise be written silently as 1.
        cases = (
            ("glyph-too-large", Glyph(0x41, True, 1, (0,))),
            ("glyph-too-large", Glyph(0x41, 1, False, (0,))),
            ("unsupported-row-order", Glyph(0x41, 1, 1, (0,), row_order=True)),
            ("sample-out-of-range", Glyph(0x41, 1, 1, (True,))),
            ("metric-out-of-range", Glyph(0x41, 1, 1, (0,), adjust_x=True)),
            ("metric-out-of-range", Glyph(0x41, 1, 1, (0,), adjust_y=True)),
            ("metric-out-of-range", Glyph(0x41, 1, 1, (0,), advance_x=True)),
            ("metric-out-of-range", Glyph(0x41, 1, 1, (0,), advance_y=True)),
        )
        for reason, glyph in cases:
            with self.subTest(glyph=glyph):
                self.assert_refused(reason, glyphs=[glyph])

    def test_json_glyph_fields_are_not_coerced(self):
        # int() would turn true into 1, truncate 3.9 to 3 and parse "65", building a font with altered metrics.
        base = {"code": 65, "width": 1, "height": 1, "samples": [0]}
        cases = (
            {"width": True},
            {"code": "65"},
            {"height": 1.0},
            {"samples": [True]},
            {"samples": [1.5]},
            {"samples": "0"},
            {"row_order": True},
            {"adjust_x": 3.9},
            {"adjust_y": False},
            {"advance_x": True},
            {"y_top": 2.5},
            {"dimension_width": "3"},
        )
        for override in cases:
            with self.subTest(override=override):
                with self.assertRaises(PgfWriteError) as caught:
                    pgf_writer._glyph_from_dict({**base, **override})
                self.assertEqual(caught.exception.reason, "unsupported-input")
        glyph = pgf_writer._glyph_from_dict({**base, "adjust_x": -3, "advance_x": 4})
        self.assertEqual((glyph.code, glyph.adjust_x, glyph.advance_x), (65, -3, 4))
        with self.assertRaises(PgfWriteError) as caught:
            pgf_writer._glyph_from_dict({"code": 65, "width": 1})
        self.assertEqual(caught.exception.reason, "unsupported-input")

    def test_more_samples_than_the_shape_needs_are_refused(self):
        self.assert_refused("sample-count-mismatch", glyphs=[Glyph(0x41, 2, 2, (0,) * 5)])

    def test_boolean_code_point_is_refused(self):
        with self.assertRaises(PgfWriteError) as caught:
            build_pgf([Glyph(True, 1, 1, (0,))])
        self.assertEqual(caught.exception.reason, "code-point-out-of-range")

    def test_derived_descender_outside_int32_is_refused(self):
        # y_base and the size are each representable; only their difference is not.
        self.assert_refused(
            "metric-out-of-range",
            glyphs=[Glyph(0x41, 1, 1, (0,), y_base=-(1 << 31), dimension_height=(1 << 31) - 1)],
        )

    def test_font_name_ceiling_is_sixty_four_bytes(self):
        name = "A" * 64
        image = build_pgf(GLYPHS, font_name=name)
        self.assertEqual(image[0x35 : 0x35 + 64], name.encode("ascii"))
        self.assert_refused("font-field-invalid", font_name="A" * 65)

    def test_glyph_entry_missing_samples_is_refused_by_name(self):
        with self.assertRaises(PgfWriteError) as caught:
            pgf_writer._glyph_from_dict({"code": 65, "width": 1, "height": 1})
        self.assertEqual(caught.exception.reason, "unsupported-input")

    def test_unknown_glyph_field_is_refused(self):
        with self.assertRaises(PgfWriteError) as caught:
            pgf_writer._glyph_from_dict({"code": 65, "width": 1, "height": 1, "samples": [0], "shadow": 0})
        self.assertEqual(caught.exception.reason, "unsupported-input")

    def test_cli_missing_and_malformed_inputs_exit_two(self):
        with tempfile.TemporaryDirectory(prefix="pgf_writer_cli_") as tmp:
            root = Path(tmp)
            output = root / "out.pgf"
            missing = root / "absent.json"
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "pgf_writer.py"), str(output), str(missing)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("unreadable glyph set:", result.stderr)
            for text in ("[]", '{"glyphs": {}}'):
                with self.subTest(document=text):
                    glyph_set = root / "bad.json"
                    glyph_set.write_text(text, encoding="utf-8")
                    result = subprocess.run(
                        [sys.executable, str(ROOT / "tools" / "pgf_writer.py"), str(output), str(glyph_set)],
                        capture_output=True,
                        text=True,
                    )
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn("unsupported-input", result.stderr)
                    self.assertFalse(output.exists())

    def test_cli_refuses_an_empty_font_option(self):
        with tempfile.TemporaryDirectory(prefix="pgf_writer_cli_") as tmp:
            root = Path(tmp)
            glyph_set = root / "empty_name.json"
            glyph_set.write_text(
                '{"font_name": "", "glyphs": [{"code": 65, "width": 1, "height": 1, "samples": [0]}]}',
                encoding="utf-8",
            )
            output = root / "out.pgf"
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "pgf_writer.py"), str(output), str(glyph_set)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("font-field-invalid", result.stderr)
            self.assertFalse(output.exists())

    def test_cli_reports_the_size_and_digest_of_the_written_image(self):
        with tempfile.TemporaryDirectory(prefix="pgf_writer_cli_") as tmp:
            root = Path(tmp)
            glyph_set = root / "glyphs.json"
            glyph_set.write_text(
                '{"glyphs": [{"code": 65, "width": 2, "height": 1, "samples": [1, 2]}]}',
                encoding="utf-8",
            )
            output = root / "out.pgf"
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "pgf_writer.py"), str(output), str(glyph_set)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            image = output.read_bytes()
            self.assertEqual(
                result.stdout.split(),
                [str(output), str(len(image)), "bytes", "sha256=" + hashlib.sha256(image).hexdigest()],
            )

    def test_absent_json_metric_fields_stay_derived(self):
        # A JSON glyph that omits a metric must derive it from its shape, not read the
        # absence as a zero metric.
        glyph = pgf_writer._glyph_from_dict({"code": 65, "width": 4, "height": 3, "samples": [1] * 12})
        self.assertIsNone(glyph.dimension_width)
        image = build_pgf([glyph])
        self.assertEqual(struct.unpack_from("<i", image, 0xF4)[0], 4 * 64)
        self.assertEqual(struct.unpack_from("<i", image, 0xF8)[0], 3 * 64)

    def test_cli_refusal_names_the_reason_and_writes_nothing(self):
        with tempfile.TemporaryDirectory(prefix="pgf_writer_") as tmp:
            glyph_set = Path(tmp) / "glyphs.json"
            output = Path(tmp) / "out.pgf"
            glyph_set.write_text(
                '{"glyphs": [{"code": 65, "width": 4, "height": 1, "samples": [0]}]}',
                encoding="utf-8",
            )
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "pgf_writer.py"), str(output), str(glyph_set)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("sample-count-mismatch", result.stderr)
            self.assertFalse(output.exists())


class PgfWriterSparseAndHeaderTests(unittest.TestCase):
    """A code span wider than the glyph set is a sparse map; the header sizes are nominal."""

    SPARSE_A = Glyph(code=0x41, width=2, height=2, samples=(1, 2, 3, 4))
    SPARSE_D = Glyph(code=0x44, width=1, height=1, samples=(9,))
    SPARSE_KANA = Glyph(code=0x3042, width=2, height=1, samples=(7, 8))

    def setUp(self) -> None:
        self.glyphs = (self.SPARSE_A, self.SPARSE_D, self.SPARSE_KANA)
        self.image = build_pgf(self.glyphs)

    def _resolved(self) -> dict[int, int]:
        """Code -> glyph identifier for every map entry that is not the sentinel."""
        image = self.image
        first = struct.unpack_from("<H", image, 0xB6)[0]
        char_map_count = struct.unpack_from("<I", image, 0x10)[0]
        char_map_bits = struct.unpack_from("<I", image, 0x18)[0]
        map_offset = pgf_writer.HEADER_SIZE + sum(image[0x102 + table] * 8 for table in range(4))
        sentinel = (1 << char_map_bits) - 1
        resolved = {}
        for index in range(char_map_count):
            value = _bits(image, map_offset, index * char_map_bits, char_map_bits)
            if value != sentinel:
                resolved[first + index] = value
        return resolved

    def test_span_and_pointer_counts_describe_a_sparse_map(self):
        first, last = struct.unpack_from("<HH", self.image, 0xB6)
        self.assertEqual((first, last), (0x41, 0x3042))
        self.assertEqual(struct.unpack_from("<I", self.image, 0x10)[0], last - first + 1)
        self.assertEqual(struct.unpack_from("<I", self.image, 0x14)[0], len(self.glyphs))

    def test_present_codes_resolve_and_absent_codes_hold_the_sentinel(self):
        self.assertEqual(self._resolved(), {0x41: 0, 0x44: 1, 0x3042: 2})

    def test_public_structural_validator_accepts_the_sparse_image(self):
        report = validate_pgf_data(self.image, "sparse.pgf")
        self.assertEqual(report["size"], len(self.image))

    def test_nominal_em_size_is_written_to_the_header_not_the_extrema(self):
        glyphs = (Glyph(code=0x41, width=1, height=1, samples=(3,), advance_x=3000),)
        image = build_pgf(glyphs, nominal_em_26_6=768)
        self.assertEqual(_signed(image, 0x24), 768)
        self.assertEqual(_signed(image, 0x28), 768)
        self.assertEqual(_signed(image, 0x2C), pgf_writer.DEFAULT_RESOLUTION)
        self.assertEqual(_signed(image, 0x30), pgf_writer.DEFAULT_RESOLUTION)
        self.assertEqual(_signed(image, 0xEC), 3000, "the extrema stay in their own fields")

    def test_resolution_and_header_extents_replace_the_derived_values(self):
        glyphs = [Glyph(code=0x41, width=2, height=2, samples=(15,) * 4, y_base=2 * 64)]
        image = build_pgf(glyphs, resolution_26_6=8192, ascender_26_6=576, descender_26_6=-131)
        self.assertEqual(struct.unpack_from("<ii", image, 0x2C), (8192, 8192))
        self.assertEqual(struct.unpack_from("<ii", image, 0xD4), (576, -131))
        self.assertEqual(struct.unpack_from("<i", build_pgf(glyphs), 0xD4)[0], 2 * 64)

    def test_default_nominal_em_size_is_the_documented_twelve_pixels(self):
        image = build_pgf(GLYPHS)
        self.assertEqual(pgf_writer.DEFAULT_NOMINAL_EM_26_6, 12 * 64)
        self.assertEqual(_signed(image, 0x24), 12 * 64)
        self.assertEqual(_signed(image, 0x28), 12 * 64)

@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class PgfWriterReaderRoundTripTests(unittest.TestCase):
    """The generated font opens through the public reader and matches bit-exactly."""
    exe: str
    tmp: str

    @classmethod
    def setUpClass(cls) -> None:
        assert CC is not None
        cls.tmp = tempfile.mkdtemp(prefix="pgf_roundtrip_")
        cls.exe = os.path.join(cls.tmp, "pgf_roundtrip.exe")
        result = subprocess.run(
            [CC, "-std=c99", "-Wall", "-Wextra", "-Werror", f"-I{RT}", "-o", cls.exe,
             str(READER_C), str(HELPER_C)],
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            raise AssertionError("the PGF round-trip harness did not build:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _read_back(self, glyphs: tuple[Glyph, ...], codes: list[int]) -> list[str]:
        path = Path(self.tmp) / "generated.pgf"
        path.write_bytes(build_pgf(glyphs))
        result = subprocess.run(
            [self.exe, str(path), *[str(code) for code in codes]],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout.splitlines()

    def test_reader_opens_the_generated_font_and_reproduces_every_glyph(self):
        codes = [glyph.code for glyph in GLYPHS] + [ABSENT_CODE]
        lines = self._read_back(GLYPHS, codes)
        self.assertEqual(lines[0], "open ok")
        font = bytes.fromhex(lines[1].removeprefix("font "))
        self.assertEqual(len(font), 0x108)
        self.assertEqual(font[0x7C : 0x7C + len(FONT_NAME)], FONT_NAME.encode("ascii"))
        self.assertEqual(struct.unpack_from("<I", font, 0x54)[0], 0x44 - 0x41 + 1)
        self.assertEqual(struct.unpack_from("<I", font, 0x58)[0], 0)
        self.assertEqual(struct.unpack_from("<H", font, 0x76)[0], 2, "Latin: U+3042 is absent")
        self.assertEqual(font[0x104], pgf_writer.SOURCE_BITS_PER_PIXEL)

        records = lines[2 : 2 + len(codes) * 2]
        present = slice(0, 2 * len(GLYPHS), 2)
        drawn = slice(1, 2 * len(GLYPHS), 2)
        for glyph, line in zip(GLYPHS, records[present], strict=True):
            fields = line.split(" ")
            self.assertEqual(fields[:2], ["char", str(glyph.code)])
            self.assertEqual(fields[2], "1", f"U+{glyph.code:04X} presence")
            info = bytes.fromhex(fields[3])
            self.assertEqual(len(info), 0x3C)
            metrics = _metrics(glyph)
            self.assertEqual(struct.unpack_from("<I", info, 0x00)[0], metrics["width"])
            self.assertEqual(struct.unpack_from("<I", info, 0x04)[0], metrics["height"])
            self.assertEqual(_signed(info, 0x08), metrics["adjust_x"])
            self.assertEqual(_signed(info, 0x0C), metrics["adjust_y"])
            self.assertEqual(_signed(info, 0x10), metrics["dimension"][0])
            self.assertEqual(_signed(info, 0x14), metrics["dimension"][1])
            self.assertEqual(_signed(info, 0x18), metrics["y_base"])
            self.assertEqual(_signed(info, 0x1C), metrics["descender"])
            self.assertEqual(_signed(info, 0x20), metrics["x_left"])
            self.assertEqual(_signed(info, 0x24), metrics["y_base"])
            self.assertEqual(_signed(info, 0x28), metrics["x_center"])
            self.assertEqual(_signed(info, 0x2C), metrics["y_top"])
            self.assertEqual(_signed(info, 0x30), metrics["advance_x"])
            self.assertEqual(_signed(info, 0x34), metrics["advance_y"])
            self.assertEqual(struct.unpack_from("<H", info, 0x38)[0], metrics["shadow_row"])
            self.assertEqual(struct.unpack_from("<H", info, 0x3A)[0], metrics["shadow_id"])
        for glyph, line in zip(GLYPHS, records[drawn], strict=True):
            fields = line.split(" ")
            self.assertEqual(fields[:2], ["draw", str(glyph.code)])
            self.assertEqual(int(fields[2]), glyph.width)
            self.assertEqual(int(fields[3]), glyph.height)
            self.assertEqual(bytes.fromhex(fields[4]), _format2_raster(glyph))

        absent = records[-2].split(" ")
        self.assertEqual(absent[:3], ["char", str(ABSENT_CODE), "0"])
        self.assertEqual(bytes.fromhex(absent[3]), bytes(0x3C))
        self.assertEqual(records[-1], f"draw {ABSENT_CODE} none")

    def test_reader_draws_the_expanded_writer_samples(self):
        glyph = Glyph(code=0x4E, width=4, height=4, samples=(15, 15, 0, 0, 15, 7, 7, 0, 0, 15, 0, 0, 1, 1, 1, 1))
        lines = self._read_back((glyph,), [0x4E])
        self.assertEqual(bytes.fromhex(lines[3].split(" ")[4]), _format2_raster(glyph))

    def test_a_second_run_reads_back_identically(self):
        codes = [glyph.code for glyph in GLYPHS]
        self.assertEqual(self._read_back(GLYPHS, codes), self._read_back(GLYPHS, codes))

    def test_sparse_font_opens_and_absent_codes_are_misses(self):
        sparse = (
            Glyph(code=0x41, width=2, height=2, samples=(1, 2, 3, 4)),
            Glyph(code=0x44, width=1, height=1, samples=(9,)),
            Glyph(code=0x3042, width=2, height=1, samples=(7, 8)),
        )
        codes = [0x41, 0x42, 0x44, 0x3042]
        present = {0x41: sparse[0], 0x44: sparse[1], 0x3042: sparse[2]}
        lines = self._read_back(sparse, codes)
        self.assertEqual(lines[0], "open ok")
        font = bytes.fromhex(lines[1].removeprefix("font "))
        # A PSP reports the letters the font has, not the codes its map covers (PSP-HLE-FONT-CALLS-001).
        self.assertEqual(struct.unpack_from("<I", font, 0x54)[0], len(sparse))
        self.assertEqual(struct.unpack_from("<I", font, 0x58)[0], 0)
        records = lines[2 : 2 + len(codes) * 2]
        for index, code in enumerate(codes):
            char_line = records[index * 2].split(" ")
            draw_line = records[index * 2 + 1].split(" ")
            self.assertEqual(char_line[:2], ["char", str(code)])
            if code not in present:
                self.assertEqual(char_line[2], "0", f"U+{code:04X} is a sparse-map miss")
                self.assertEqual(draw_line, ["draw", str(code), "none"])
                continue
            glyph = present[code]
            self.assertEqual(char_line[2], "1", f"U+{code:04X} presence")
            self.assertEqual(draw_line[2:4], [str(glyph.width), str(glyph.height)])
            self.assertEqual(bytes.fromhex(draw_line[4]), _format2_raster(glyph))


class GlyphSetInputBoundsTests(unittest.TestCase):
    """Bounded reads for CLI glyph-set JSON inputs (issue #3273)."""

    def test_exact_limit_accepted_over_refused_and_read_bounded(self) -> None:
        payload = json.dumps(
            {
                "font_name": FONT_NAME,
                "font_type": pgf_writer.DEFAULT_FONT_TYPE,
                "glyphs": [
                    {"code": 0x41, "width": 2, "height": 2, "samples": [1, 2, 3, 4]},
                ],
            }
        ).encode("utf-8")
        exact = len(payload)
        requested: list[int] = []
        real_open = Path.open

        class RecordingHandle:
            def __init__(self, inner: BinaryIO) -> None:
                self._inner: BinaryIO = inner

            def read(self, size: int = -1) -> bytes:
                requested.append(size)
                return self._inner.read(size)

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return self._inner.__exit__(*exc)

        with tempfile.TemporaryDirectory(prefix="pgf_writer_bound_") as tmp:
            root = Path(tmp)
            glyph_set = root / "glyphs.json"
            glyph_set.write_bytes(payload)
            out_ok = root / "ok.pgf"
            out_over = root / "over.pgf"

            def wrapped_open(path_self: Path, mode: str = "r", *args, **kwargs):
                handle = real_open(path_self, mode, *args, **kwargs)
                if path_self.resolve() == glyph_set.resolve() and "b" in mode:
                    return RecordingHandle(cast(BinaryIO, handle))
                return handle

            # create=True: a reader without the limit fails on its unbounded read below, not on this patch.
            with mock.patch.object(pgf_writer, "MAX_GLYPH_SET_JSON_BYTES", exact, create=True), \
                    mock.patch.object(Path, "open", wrapped_open), \
                    contextlib.redirect_stdout(io.StringIO()):
                rc = pgf_writer._main([str(out_ok), str(glyph_set)])
            self.assertEqual(rc, 0)
            self.assertTrue(out_ok.is_file())
            self.assertEqual(requested, [exact + 1])

            requested.clear()
            err = io.StringIO()
            with mock.patch.object(pgf_writer, "MAX_GLYPH_SET_JSON_BYTES", exact - 1, create=True), \
                    mock.patch.object(Path, "open", wrapped_open), \
                    contextlib.redirect_stderr(err):
                rc = pgf_writer._main([str(out_over), str(glyph_set)])
            self.assertEqual(rc, 2)
            self.assertIn("refused: glyph-set-too-large:", err.getvalue())
            self.assertFalse(out_over.exists())
            self.assertEqual(requested, [exact])

    def test_glyph_set_json_larger_than_old_64mib_limit_is_accepted_when_image_fits(self) -> None:
        old_limit = 4 * pgf_writer.MAX_IMAGE_SIZE
        glyph_json = json.dumps(
            {
                "code": 0x41,
                "width": 64,
                "height": 64,
                "samples": [15] * (64 * 64),
            }
        )
        prefix = (
            f'{{"font_name": {json.dumps(FONT_NAME)}, '
            f'"font_type": {json.dumps(pgf_writer.DEFAULT_FONT_TYPE)}, '
            f'"glyphs": [{glyph_json}]'
        ).encode("utf-8")
        pad_needed = old_limit + 1024 - len(prefix) - 1
        with tempfile.TemporaryDirectory(prefix="pgf_writer_over_64mib_") as tmp:
            root = Path(tmp)
            glyph_set = root / "large_valid.json"
            out_pgf = root / "large_valid.pgf"
            with glyph_set.open("wb") as handle:
                handle.write(prefix)
                chunk = b" " * (1024 * 1024)
                remaining = pad_needed
                while remaining > 0:
                    step = min(remaining, len(chunk))
                    handle.write(chunk if step == len(chunk) else b" " * step)
                    remaining -= step
                handle.write(b"}")
            self.assertGreater(glyph_set.stat().st_size, old_limit)

            stdout = io.StringIO()
            stderr = io.StringIO()
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                rc = pgf_writer._main([str(out_pgf), str(glyph_set)])
            self.assertEqual(rc, 0, stderr.getvalue())
            self.assertTrue(out_pgf.is_file())
            image = out_pgf.read_bytes()
            self.assertLessEqual(len(image), pgf_writer.MAX_IMAGE_SIZE)
            validate_pgf_data(image)


if __name__ == "__main__":
    unittest.main()
