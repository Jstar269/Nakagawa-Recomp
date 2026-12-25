#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Deterministic OpenType/TTF -> PSP PGF converter for public fixtures (issue #313).

The converter reads a pinned TrueType-outline font, rasterizes the requested
code points to 4-bit alpha samples, and emits the PGF container written by
``pgf_writer.build_pgf`` so the public reader ``src/rt/pgf_public.c`` can open
the result through its published ABI.  The behaviour contract lives in
``docs/cleanroom/PGF_CONVERTER_SPEC.md``; this module is the project-authored
implementation of that specification.

Determinism is a hard property, mirroring ``pgf_writer``.  Every value --
scaling, curve flattening, the supersample grid, coverage rounding, iteration
order, and the manifest JSON -- is a pure function of the input bytes, the
pinned parameters, and documented integer/rational arithmetic.  No clock,
locale, environment variable, hash-order iteration, or random source is
consulted, so the same pinned input and converter revision produce
byte-identical PGF and manifest output on every supported host.

Malformed or unsupported input is refused by name through
:class:`TtfConvertError`; nothing is clamped, guessed, or silently dropped.
The CLI writes no file until every stage has succeeded, and puts the PGF in place last, complete:
a PGF under its final name has its manifest and licence text beside it (issue #5695).

Scope boundaries (see the specification): TrueType ``glyf`` outlines only (no
CFF, no variable fonts), no hint execution, no kerning pairs (PGF carries
per-glyph advances only), and honest project-owned output names -- firmware
font names, vendor camouflage names, and reserved or trademark font names are
refused rather than reproduced (the denylist lives in ``pgf_writer``).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import struct
import sys
import time
import unicodedata
from collections.abc import Callable
from dataclasses import dataclass, replace
from fractions import Fraction
from pathlib import Path, PurePosixPath

try:  # pragma: no cover - the tests import both styles
    from . import pgf_writer
except ImportError:  # direct script execution
    # Python's embeddable distribution, which the release ZIP bundles for BUILD PACKAGE,
    # never puts the script's own folder on sys.path (its ._pth file wins), so add tools/
    # before importing the sibling module, as nk_cli.py does.
    _TOOLS_DIR = str(Path(__file__).resolve().parent)
    if _TOOLS_DIR not in sys.path:
        sys.path.insert(0, _TOOLS_DIR)
    import pgf_writer  # type: ignore[no-redef]

CONVERTER_NAME = "ttf2pgf"
CONVERTER_VERSION = "0.10.0"
SPEC_PATH = "docs/cleanroom/PGF_CONVERTER_SPEC.md"
PIN_SCHEMA = "font-pin/v1"
#: The ``schema_version`` of a static font list that may serve as a pin (spec section 7).
FONT_LIST_SCHEMA_VERSION = 1

#: Output supersampling grid: 8x8 sub-samples per pixel before the 4-bit round.
SUPERSAMPLE = 8
SUB_PIXEL = 64 // SUPERSAMPLE  #: sub-sample step in 26.6 units (8 units)
#: Quadratic flatness threshold: second-difference manhattan norm in 26.6 units.
FLATNESS = Fraction(2, 1)
#: Hard bound for the recursive flattener; the second difference shrinks 4x per
#: level, so a well-formed outline converges long before this depth.
MAX_CURVE_DEPTH = 24
#: Flattening runs on integers: 26.6 coordinates times 2**_SCALE_BITS.  An implied
#: on-curve midpoint halves once and each flattening level halves twice, so after at most
#: 1 + 2 * MAX_CURVE_DEPTH halvings every coordinate is still an exact integer, and the
#: result is the same exact dyadic rational arithmetic the specification describes.
_SCALE_BITS = 2 * MAX_CURVE_DEPTH + 2
MAX_COMPOSITE_DEPTH = 8
MAX_COMPOSITE_COMPONENTS = 64

MIN_PPEM = 1
MAX_PPEM = 128
#: Synthetic emboldening strengths are whole sub-samples (eighths of a pixel), at most
#: one pixel per axis; the advance allowance uses the same unit.
MAX_EMBOLDEN = SUPERSAMPLE
#: Letter-spacing (tracking) is also in sub-samples: up to one pixel tighter, two pixels looser.
MIN_TRACKING = -SUPERSAMPLE
MAX_TRACKING = 2 * SUPERSAMPLE
#: The code points ``--digit-advance`` sets to one advance (tabular figures).
DIGIT_CODES = tuple(range(0x30, 0x3A))
DEFAULT_PPEM = 12
DEFAULT_CODES = "0x20-0x7E"
ELLIPSIS_CODE = 0x2026
FULL_STOP_CODE = 0x2E
#: ``--snap-overshoot`` (spec section 3, rule 13): the band is up to one pixel, in sub-samples,
#: and the flat edges come from these reference glyphs: baseline and cap height from ``H``,
#: x-height from ``x``.
MAX_SNAP_OVERSHOOT = SUPERSAMPLE
#: ``--scale-x`` (spec section 3, rule 14): horizontal scale of outlines and advances in thousandths;
#: 1000 is off. The bounds keep a letter recognisably the source face's.
SCALE_X_NEUTRAL = 1000
MIN_SCALE_X = 800
MAX_SCALE_X = 1250
#: Rule 16: the vertical advance and the vertical origin are given in thousandths of the em the
#: header declares (its nominal size at its resolution); one em by default.
VERTICAL_ADVANCE_DEFAULT = 1000
MIN_VERTICAL = 1
MAX_VERTICAL = 2000
SNAP_CAP_REFERENCE = 0x48
SNAP_X_REFERENCE = 0x78
DEFAULT_FONT_NAME = "Nakagawa Open Latin"
DEFAULT_FONT_TYPE = "Regular"
JAPANESE_CODE_POINTS_SHA256 = "abc5302681a3c700179f29ac22a7c8082ed087a07b4cf8c3de4de5f73e7e0889"
LATIN_CODE_POINTS_SHA256 = "7fbcaac92248acdb1c2704c3fef2181e7bc49f2b0e9d0f970cd029fb58057340"
JAPANESE_TEXT_CODE_POINTS_SHA256 = "7c737cfedb45385d553dbfeecce9949135f185b5ca31ce486428cd4082904497"
JAPANESE_TEXT_CODE_POINT_COUNT = 7575
JIS_X_0213_CODE_POINTS_SHA256 = "5e98d45edcb70dd3a969c30c07b5630fab2b3fe8c79e8dcefa42d07b97029fb7"
JIS_X_0213_CODE_POINT_COUNT = 10905
KOREAN_CODE_POINTS_SHA256 = "50596a7f6e0e5158561147eae40a38edc12c28b1a4be3efff6d717c74b638bc4"

SCALER_TRUE = 0x00010000
SCALER_APPLE_TRUE = 0x74727565  # 'true'
SCALER_OTTO = 0x4F54544F  # 'OTTO': PostScript outlines, refused by name
REQUIRED_TABLES = ("cmap", "glyf", "head", "hhea", "hmtx", "loca", "maxp")
OUTLINE_TABLE_REFUSALS = ("CFF ", "CFF2")
#: Tables that only a variable font carries. ``STAT`` is not among them: the members of a static
#: family carry it too, to name their place in the family (OpenType 1.8 ``STAT`` table).
VARIABLE_FONT_TABLES = ("fvar", "gvar", "cvar", "avar", "HVAR", "MVAR", "VVAR")

SUPPORTED_CMAP_FORMATS = (0, 4, 6, 12)
#: Deterministic subtable preference: Unicode platforms first, then Microsoft
#: full-repertoire and Microsoft BMP Unicode records.
CMAP_PRIORITY = ((0, 3), (0, 4), (0, 2), (0, 1), (0, 0), (3, 10), (3, 1), (3, 6))

MAX_TABLE_COUNT = 512
MAX_CODE = 0xFFFF
#: Maximum TrueType input size (64 MiB), matching NK_UI_TTF_MAX_FONT_FILE in src/ui/nk_ui_ttf.c.
MAX_TTF_FILE_BYTES = 64 * 1024 * 1024

# Composite glyf flags (OpenType specification).
_ARG_WORDS = 0x0001
_ARGS_XY = 0x0002
_A_SCALE = 0x0008
_MORE = 0x0020
_XY_SCALE = 0x0040
_TWO_BY_TWO = 0x0080
_INSTRUCTIONS = 0x0100
_SCALED_OFFSET = 0x0800

# Simple glyf point flags.
_ON_CURVE = 0x01
_X_SHORT = 0x02
_Y_SHORT = 0x04
_REPEAT = 0x08
_X_SAME = 0x10
_Y_SAME = 0x20


class TtfConvertError(ValueError):
    """A named refusal from the converter.

    :attr:`reason` is the stable reason name asserted by the tests and printed
    by the CLI; the rest of the message is human context.
    """

    def __init__(self, reason: str, detail: str) -> None:
        super().__init__(f"{reason}: {detail}")
        self.reason = reason


def _refuse(reason: str, detail: str) -> TtfConvertError:
    return TtfConvertError(reason, detail)


def _read_font_bytes(path: Path) -> bytes:
    """Open *path* once and read at most ``MAX_TTF_FILE_BYTES``, refusing larger files."""
    limit = MAX_TTF_FILE_BYTES
    with path.open("rb") as handle:
        data = handle.read(limit + 1)
    if len(data) > limit:
        raise _refuse(
            "font-too-large",
            f"{path.name} exceeds the {limit}-byte TrueType input limit",
        )
    return data


# ---------------------------------------------------------------------------
# Source pin: input attribution and licence material
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class SourcePin:
    """Verified provenance for one pinned input font (schema ``font-pin/v1``)."""

    path: Path
    sha256: str
    size_bytes: int
    spdx: str
    copyright: str
    license_text: str
    license_text_sha256: str
    license_text_file: str
    reserved_font_names: tuple[str, ...]
    source: dict[str, str]
    family: str | None


def _hex64(value: object, label: str) -> str:
    if not isinstance(value, str) or len(value) != 64 or any(c not in "0123456789abcdef" for c in value):
        raise _refuse("pin-invalid", f"{label} must be a lowercase 64-character SHA-256 hex string")
    return value


def _string(value: object, label: str) -> str:
    if not isinstance(value, str) or not value:
        raise _refuse("pin-invalid", f"{label} must be a non-empty string")
    return value


def _read_license_text(text_path: Path, text_digest: str) -> str:
    try:
        license_text = text_path.read_bytes().decode("utf-8")
    except OSError as exc:
        raise _refuse("pin-invalid", f"cannot read licence text {text_path}: {exc}") from exc
    except UnicodeDecodeError as exc:
        raise _refuse("pin-invalid", f"licence text {text_path} is not UTF-8: {exc}") from exc
    actual_text_digest = hashlib.sha256(license_text.encode("utf-8")).hexdigest()
    if actual_text_digest != text_digest:
        raise _refuse(
            "pin-license-mismatch",
            f"licence text SHA-256 {actual_text_digest} does not match the pin {text_digest}",
        )
    return license_text


def _load_font_list_pin(pin_path: Path, document: dict, input_bytes: bytes, input_path: Path | None) -> SourcePin:
    """Verify the input against its record in a static font list (``FONT_LIST_SCHEMA_VERSION``).

    The list is the project's record of fonts it already ships (``assets/fonts/ui/manifest.json``):
    each entry gives a repository path, digest, size, licence file and digest, and upstream origin.
    The input must be the entry's file by name and digest, and the licence text is the entry's
    licence file beside the input. The list records no copyright line, so the licence text's first
    paragraph, which must begin with ``Copyright``, is it; a paragraph that names a Reserved Font
    Name the entry does not list is refused, so a reserved name is never missed (spec section 7).
    """
    if input_path is None:
        raise _refuse("pin-invalid", f"{pin_path} is a font list: the input font's path is needed to find its licence")
    fonts = document.get("fonts")
    upstream = document.get("upstream")
    if not isinstance(fonts, list) or not isinstance(upstream, dict):
        raise _refuse("pin-invalid", f"{pin_path} must carry a fonts list and an upstream object")
    digest = hashlib.sha256(input_bytes).hexdigest()
    matches = [entry for entry in fonts if isinstance(entry, dict) and entry.get("sha256") == digest]
    if len(matches) != 1:
        raise _refuse("pin-digest-mismatch", f"input SHA-256 {digest} is not the digest of exactly one entry of {pin_path}")
    entry = matches[0]
    file_name = PurePosixPath(_string(entry.get("file"), "fonts[].file"))
    if file_name.name != input_path.name:
        raise _refuse("pin-invalid", f"the entry with the input's digest is {file_name.name}, not {input_path.name}")
    if entry.get("static") is not True:
        raise _refuse("pin-invalid", f"{file_name.name} is not recorded as a static font")
    size = entry.get("size_bytes")
    if not isinstance(size, int) or isinstance(size, bool) or size != len(input_bytes):
        raise _refuse("pin-size-mismatch", f"input is {len(input_bytes)} bytes, the font list records {size!r}")
    license_file = PurePosixPath(_string(entry.get("license_file"), "fonts[].license_file"))
    if license_file.parent != file_name.parent:
        raise _refuse("pin-invalid", f"the licence {license_file} is not beside {file_name}")
    text_digest = _hex64(entry.get("license_sha256"), "fonts[].license_sha256")
    license_text = _read_license_text(input_path.parent / license_file.name, text_digest)
    notice = license_text.replace("\r\n", "\n").split("\n\n", 1)[0].strip()
    if not notice.startswith("Copyright"):
        raise _refuse("pin-invalid", f"the licence text {license_file.name} does not begin with its copyright notice")
    names = entry.get("reserved_font_names", [])
    if not isinstance(names, list) or any(not isinstance(name, str) or not name for name in names):
        raise _refuse("pin-invalid", "fonts[].reserved_font_names must be a list of non-empty strings")
    if "reserved font" in notice.casefold() and not names:
        raise _refuse("pin-invalid", f"the copyright notice of {license_file.name} reserves a font name the entry does not list")
    source = {
        "repository": _string(upstream.get("repository"), "upstream.repository"),
        "commit": _string(upstream.get("commit"), "upstream.commit"),
        "path": _string(entry.get("upstream_path"), "fonts[].upstream_path"),
        "upstream_sha256": _hex64(entry.get("upstream_sha256"), "fonts[].upstream_sha256"),
        "source_kind": _string(entry.get("source_kind"), "fonts[].source_kind"),
    }
    instance = entry.get("instance")
    if instance is not None:
        if not isinstance(instance, dict) or not instance:
            raise _refuse("pin-invalid", "fonts[].instance must be a non-empty object when present")
        source["instance"] = ",".join(f"{axis}={value}" for axis, value in sorted(instance.items()))
    return SourcePin(
        path=pin_path,
        sha256=digest,
        size_bytes=size,
        spdx=_string(entry.get("license_spdx"), "fonts[].license_spdx"),
        copyright=" ".join(notice.split()),
        license_text=license_text,
        license_text_sha256=text_digest,
        license_text_file=license_file.name,
        reserved_font_names=tuple(names),
        source=source,
        family=_string(entry.get("family"), "fonts[].family"),
    )


def load_pin(pin_path: Path, input_bytes: bytes, input_path: Path | None = None) -> SourcePin:
    """Load and verify the source pin against the exact input bytes.

    The pin binds the input digest, the licence text bytes, and the reserved
    font names the output name must avoid.  Any mismatch is a named refusal.
    A pin is a ``font-pin/v1`` file or, for a font the project already ships,
    the static font list that records it (``input_path`` then names the font).
    """
    try:
        document = json.loads(pin_path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise _refuse("pin-invalid", f"cannot read {pin_path}: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise _refuse("pin-invalid", f"{pin_path} is not valid JSON: {exc}") from exc
    if not isinstance(document, dict):
        raise _refuse("pin-invalid", f"{pin_path} must contain a JSON object")
    if "schema" not in document and document.get("schema_version") == FONT_LIST_SCHEMA_VERSION:
        return _load_font_list_pin(pin_path, document, input_bytes, input_path)
    if document.get("schema") != PIN_SCHEMA:
        raise _refuse("pin-invalid", f"schema must be {PIN_SCHEMA!r}")

    digest = hashlib.sha256(input_bytes).hexdigest()
    pinned = _hex64(document.get("sha256"), "sha256")
    if digest != pinned:
        raise _refuse("pin-digest-mismatch", f"input SHA-256 {digest} does not match the pin {pinned}")
    size = document.get("size_bytes")
    if not isinstance(size, int) or isinstance(size, bool) or size != len(input_bytes):
        raise _refuse("pin-size-mismatch", f"input is {len(input_bytes)} bytes, pin records {size!r}")

    license_block = document.get("license")
    if not isinstance(license_block, dict):
        raise _refuse("pin-invalid", "license must be an object")
    spdx = _string(license_block.get("spdx"), "license.spdx")
    copyright_line = _string(license_block.get("copyright"), "license.copyright")
    text_file = _string(license_block.get("license_text"), "license.license_text")
    text_digest = _hex64(license_block.get("license_text_sha256"), "license.license_text_sha256")
    names = license_block.get("reserved_font_names")
    if not isinstance(names, list) or any(not isinstance(name, str) or not name for name in names):
        raise _refuse("pin-invalid", "license.reserved_font_names must be a list of non-empty strings")

    license_text = _read_license_text(pin_path.parent / text_file, text_digest)

    source = document.get("source")
    if not isinstance(source, dict):
        raise _refuse("pin-invalid", "source must be an object")
    for field in ("url", "repository", "path", "retrieved"):
        _string(source.get(field), f"source.{field}")

    family = document.get("family")
    if family is not None and (not isinstance(family, str) or not family):
        raise _refuse("pin-invalid", "family must be a non-empty string when present")

    return SourcePin(
        path=pin_path,
        sha256=pinned,
        size_bytes=size,
        spdx=spdx,
        copyright=copyright_line,
        license_text=license_text,
        license_text_sha256=text_digest,
        license_text_file=text_file,
        reserved_font_names=tuple(names),
        source={key: str(source[key]) for key in ("url", "repository", "path", "retrieved")},
        family=family,
    )


def validate_output_name(name: str, pin: SourcePin | None) -> None:
    """Refuse firmware, camouflage, vendor, and reserved names before anything is written."""
    reason = pgf_writer.denied_font_name(name)
    if reason is not None:
        detail = (
            "reproduces a vendor camouflage marker"
            if reason == "camouflage-font-name"
            else "contains a reserved or trademark font name"
        )
        raise _refuse(reason, f"{name!r} {detail} (see docs/provenance/FONT_ORIGINS.md)")
    lowered = name.casefold()
    if pin is not None:
        for reserved in pin.reserved_font_names:
            if reserved.casefold() in lowered:
                raise _refuse(
                    "reserved-font-name",
                    f"{name!r} contains {reserved!r}, a Reserved Font Name listed by the source pin",
                )


# ---------------------------------------------------------------------------
# Bounds-checked sfnt readers
# ---------------------------------------------------------------------------


def _u16(data: bytes, offset: int, section: str) -> int:
    if offset < 0 or offset + 2 > len(data):
        raise _refuse("malformed-font", f"{section}: read of 2 bytes at {offset} is out of bounds")
    returned: int = struct.unpack_from(">H", data, offset)[0]
    return returned


def _s16(data: bytes, offset: int, section: str) -> int:
    if offset < 0 or offset + 2 > len(data):
        raise _refuse("malformed-font", f"{section}: read of 2 bytes at {offset} is out of bounds")
    returned: int = struct.unpack_from(">h", data, offset)[0]
    return returned


def _u32(data: bytes, offset: int, section: str) -> int:
    if offset < 0 or offset + 4 > len(data):
        raise _refuse("malformed-font", f"{section}: read of 4 bytes at {offset} is out of bounds")
    returned: int = struct.unpack_from(">I", data, offset)[0]
    return returned


def _s8(data: bytes, offset: int, section: str) -> int:
    if offset < 0 or offset + 1 > len(data):
        raise _refuse("malformed-font", f"{section}: read of 1 byte at {offset} is out of bounds")
    returned: int = struct.unpack_from(">b", data, offset)[0]
    return returned


@dataclass(frozen=True)
class _Subtable:
    platform: int
    encoding: int
    offset: int
    format: int


class _Ttf:
    """Bounds-checked read view over one TrueType-outline font.

    The parsed state is immutable after construction except for the outline
    cache, which memoizes exact font-unit contours per glyph id.
    """

    def __init__(self, data: bytes) -> None:
        if len(data) > MAX_TTF_FILE_BYTES:
            raise _refuse(
                "font-too-large",
                f"font is {len(data)} bytes; exceeds the {MAX_TTF_FILE_BYTES}-byte TrueType input limit",
            )
        self.data = data
        self.tables = _parse_directory(data)
        for tag in VARIABLE_FONT_TABLES:
            if tag in self.tables:
                raise _refuse(
                    "unsupported-variable-font",
                    f"table {tag!r} marks a variable font; only static default outlines are supported",
                )
        for tag in OUTLINE_TABLE_REFUSALS:
            if tag in self.tables:
                raise _refuse(
                    "unsupported-outline-format",
                    f"table {tag!r} carries PostScript outlines; only glyf outlines are supported",
                )
        for tag in REQUIRED_TABLES:
            if tag not in self.tables:
                raise _refuse("missing-table", f"required table {tag!r} is absent")

        head = self._section("head")
        if len(head) < 54:
            raise _refuse("malformed-head", f"head is {len(head)} bytes; the specification needs 54")
        if _u32(head, 12, "head") != 0x5F0F3CF5:
            raise _refuse("malformed-head", "magicNumber is not 0x5F0F3CF5")
        self.units_per_em = _u16(head, 18, "head")
        if not 16 <= self.units_per_em <= 16384:
            raise _refuse("malformed-head", f"unitsPerEm {self.units_per_em} is outside 16..16384")
        self.loca_format = _s16(head, 50, "head")
        if self.loca_format not in (0, 1):
            raise _refuse(
                "unsupported-loca-format",
                f"indexToLocFormat {self.loca_format} is neither 0 (short) nor 1 (long)",
            )

        maxp = self._section("maxp")
        if len(maxp) < 6:
            raise _refuse("malformed-maxp", f"maxp is {len(maxp)} bytes; the specification needs 6")
        self.num_glyphs = _u16(maxp, 4, "maxp")
        if self.num_glyphs == 0:
            raise _refuse("malformed-maxp", "numGlyphs is 0")

        hhea = self._section("hhea")
        if len(hhea) < 36:
            raise _refuse("malformed-hhea", f"hhea is {len(hhea)} bytes; the specification needs 36")
        self.num_h_metrics = _u16(hhea, 34, "hhea")
        if not 0 < self.num_h_metrics <= self.num_glyphs:
            raise _refuse(
                "malformed-hhea",
                f"numberOfHMetrics {self.num_h_metrics} must be within 1..{self.num_glyphs}",
            )

        hmtx = self._section("hmtx")
        expected_hmtx = self.num_h_metrics * 4 + (self.num_glyphs - self.num_h_metrics) * 2
        if len(hmtx) != expected_hmtx:
            raise _refuse(
                "malformed-hmtx",
                f"hmtx is {len(hmtx)} bytes; the specification needs exactly {expected_hmtx}",
            )
        self.hmtx = hmtx

        loca = self._section("loca")
        step = 2 if self.loca_format == 0 else 4
        expected_loca = (self.num_glyphs + 1) * step
        if len(loca) != expected_loca:
            raise _refuse(
                "malformed-loca",
                f"loca is {len(loca)} bytes; the specification needs exactly {expected_loca}",
            )
        glyf_size = self.tables["glyf"][1]
        unpack = ">H" if step == 2 else ">I"
        offsets: list[int] = []
        previous = -1
        for index in range(self.num_glyphs + 1):
            value = struct.unpack_from(unpack, loca, index * step)[0]
            if step == 2:
                value *= 2
            if value < previous:
                raise _refuse(
                    "malformed-loca",
                    f"entry {index} ({value}) precedes entry {index - 1} ({previous})",
                )
            if value > glyf_size:
                raise _refuse(
                    "malformed-loca",
                    f"entry {index} points {value} bytes into a {glyf_size}-byte glyf table",
                )
            previous = value
            offsets.append(value)
        self.loca = offsets
        self.glyf = self._section("glyf")
        self.cmap = self._parse_cmap(self._section("cmap"))
        self._outline_cache: dict[int, list[list[tuple]]] = {}

    def _section(self, tag: str) -> bytes:
        offset, length = self.tables[tag]
        return self.data[offset : offset + length]

    def _parse_cmap(self, cmap: bytes) -> dict[int, int]:
        if len(cmap) < 4:
            raise _refuse("malformed-cmap", f"cmap is {len(cmap)} bytes; the header needs 4")
        count = _u16(cmap, 2, "cmap")
        if 4 + 8 * count > len(cmap):
            raise _refuse(
                "malformed-cmap",
                f"encoding records extend to {4 + 8 * count} bytes of a {len(cmap)}-byte table",
            )
        records: list[tuple[int, int, _Subtable]] = []
        for index in range(count):
            platform, encoding, rel = struct.unpack_from(">HHI", cmap, 4 + 8 * index)
            if rel + 2 > len(cmap):
                raise _refuse(
                    "malformed-cmap",
                    f"encoding record {index} points to offset {rel}, beyond the table",
                )
            fmt = _u16(cmap, rel, "cmap")
            try:
                rank = CMAP_PRIORITY.index((platform, encoding))
            except ValueError:
                continue
            if fmt in SUPPORTED_CMAP_FORMATS:
                records.append((rank, index, _Subtable(platform, encoding, rel, fmt)))
        records.sort(key=lambda entry: (entry[0], entry[1]))
        unsupported = False
        for _, _, subtable in records:
            try:
                return _parse_cmap_subtable(cmap, subtable)
            except TtfConvertError as exc:
                if exc.reason == "unsupported-cmap-format":
                    unsupported = True
                    continue
                raise
        if unsupported:
            raise _refuse(
                "unsupported-cmap-format",
                "no character map uses a supported subtable format (0, 4, 6, or 12)",
            )
        raise _refuse("malformed-cmap", "the font declares no usable Unicode character map")

    def glyph_id(self, code: int) -> int | None:
        """Return the mapped glyph id; the .notdef mapping counts as absent."""
        gid = self.cmap.get(code)
        if not gid or gid >= self.num_glyphs:
            return None
        return gid

    def advance_units(self, gid: int) -> int:
        if gid < self.num_h_metrics:
            return _u16(self.hmtx, gid * 4, "hmtx")
        return _u16(self.hmtx, (self.num_h_metrics - 1) * 4, "hmtx")

    def outline(self, gid: int, depth: int = 0, budget: list[int] | None = None) -> list[list[tuple]]:
        """Return one glyph's contours in font units (ints, or Fractions for scaled components)."""
        if depth > MAX_COMPOSITE_DEPTH:
            raise _refuse("composite-too-deep", f"component nesting exceeds {MAX_COMPOSITE_DEPTH} levels")
        cached = self._outline_cache.get(gid)
        if cached is not None:
            return cached
        if budget is None:
            budget = [0]
        start, end = self.loca[gid], self.loca[gid + 1]
        if start == end:
            contours: list[list[tuple]] = []
        else:
            if end - start < 10:
                raise _refuse(
                    "malformed-glyph",
                    f"glyph {gid} has {end - start} bytes; the record header needs 10",
                )
            kind = _s16(self.glyf, start, "glyf")
            if kind >= 0:
                contours = _parse_simple_glyph(self.glyf, start, end, kind, gid)
            elif kind == -1:
                contours = self._parse_composite(start, end, gid, depth, budget)
            else:
                raise _refuse(
                    "malformed-glyph",
                    f"glyph {gid} declares numberOfContours {kind}; only 0..n and -1 are defined",
                )
        if depth == 0:
            self._outline_cache[gid] = contours
        return contours

    def _parse_composite(self, start: int, end: int, gid: int, depth: int, budget: list[int]) -> list:
        glyf = self.glyf
        pos = start + 10
        components: list[tuple[int, Fraction, Fraction, Fraction, Fraction]] = []
        flags = _MORE
        while flags & _MORE:
            if pos + 4 > end:
                raise _refuse("malformed-glyph", f"composite glyph {gid} is truncated at a component header")
            flags = _u16(glyf, pos, "glyf")
            component_gid = _u16(glyf, pos + 2, "glyf")
            pos += 4
            if component_gid >= self.num_glyphs:
                raise _refuse(
                    "malformed-glyph",
                    f"composite glyph {gid} references glyph {component_gid}, beyond {self.num_glyphs}",
                )
            if flags & _ARG_WORDS:
                if pos + 4 > end:
                    raise _refuse("malformed-glyph", f"composite glyph {gid} is truncated in its arguments")
                arg1, arg2 = _s16(glyf, pos, "glyf"), _s16(glyf, pos + 2, "glyf")
                pos += 4
            else:
                if pos + 2 > end:
                    raise _refuse("malformed-glyph", f"composite glyph {gid} is truncated in its arguments")
                arg1 = _s8(glyf, pos, "glyf")
                arg2 = _s8(glyf, pos + 1, "glyf")
                pos += 2
            if not flags & _ARGS_XY:
                raise _refuse(
                    "unsupported-composite-point-args",
                    f"composite glyph {gid} matches points instead of offsets; only XY offsets are supported",
                )
            scale_x = scale_y = Fraction(1, 1)
            if flags & _A_SCALE:
                if pos + 2 > end:
                    raise _refuse("malformed-glyph", f"composite glyph {gid} is truncated in its scale")
                scale_x = scale_y = _f2dot14(_s16(glyf, pos, "glyf"))
                pos += 2
            elif flags & _XY_SCALE:
                if pos + 4 > end:
                    raise _refuse("malformed-glyph", f"composite glyph {gid} is truncated in its scales")
                scale_x = _f2dot14(_s16(glyf, pos, "glyf"))
                scale_y = _f2dot14(_s16(glyf, pos + 2, "glyf"))
                pos += 4
            elif flags & _TWO_BY_TWO:
                raise _refuse(
                    "unsupported-composite-transform",
                    f"composite glyph {gid} uses a 2x2 transform; only uniform and axis scales are supported",
                )
            offset_x: Fraction = Fraction(arg1, 1)
            offset_y: Fraction = Fraction(arg2, 1)
            if flags & _SCALED_OFFSET:
                offset_x *= scale_x
                offset_y *= scale_y
            budget[0] += 1
            if budget[0] > MAX_COMPOSITE_COMPONENTS:
                raise _refuse(
                    "composite-too-many-components",
                    f"composite expansion exceeds {MAX_COMPOSITE_COMPONENTS} components",
                )
            components.append((component_gid, offset_x, offset_y, scale_x, scale_y))
            if flags & _MORE:
                continue
            if flags & _INSTRUCTIONS:
                # Hint programs are present in the file but never executed:
                # rasterization is unhinted by specification.
                if pos + 2 > end:
                    raise _refuse(
                        "malformed-glyph",
                        f"composite glyph {gid} is truncated at its instruction length",
                    )
                length = _u16(glyf, pos, "glyf")
                if pos + 2 + length > end:
                    raise _refuse(
                        "malformed-glyph",
                        f"composite glyph {gid} declares {length} hint bytes beyond the record",
                    )
            break
        contours: list = []
        for component_gid, offset_x, offset_y, scale_x, scale_y in components:
            for contour in self.outline(component_gid, depth + 1, budget):
                contours.append(
                    [
                        (x * scale_x + offset_x, y * scale_y + offset_y, on)
                        for x, y, on in contour
                    ]
                )
        return contours


def _f2dot14(raw: int) -> Fraction:
    return Fraction(raw, 16384)


def _parse_directory(data: bytes) -> dict[str, tuple[int, int]]:
    if len(data) < 12:
        raise _refuse("malformed-font", f"file is {len(data)} bytes; the sfnt header needs 12")
    scaler = struct.unpack_from(">I", data, 0)[0]
    if scaler == SCALER_OTTO:
        raise _refuse("unsupported-outline-format", "sfnt scaler 'OTTO' carries PostScript outlines")
    if scaler not in (SCALER_TRUE, SCALER_APPLE_TRUE):
        raise _refuse("unsupported-sfnt-version", f"scaler type 0x{scaler:08X} is not a TrueType sfnt")
    count = _u16(data, 4, "directory")
    if not 1 <= count <= MAX_TABLE_COUNT:
        raise _refuse("malformed-font", f"numTables {count} is outside 1..{MAX_TABLE_COUNT}")
    if 12 + 16 * count > len(data):
        raise _refuse("malformed-font", f"the {count} directory entries extend beyond the file")
    tables: dict[str, tuple[int, int]] = {}
    for index in range(count):
        tag_raw, _checksum, offset, length = struct.unpack_from(">4sIII", data, 12 + 16 * index)
        try:
            tag = tag_raw.decode("ascii")
        except UnicodeDecodeError as exc:
            raise _refuse("malformed-font", f"directory entry {index} has a non-ASCII tag {tag_raw!r}") from exc
        if tag in tables:
            raise _refuse("malformed-font", f"table tag {tag!r} appears twice in the directory")
        if offset + length > len(data):
            raise _refuse(
                "truncated-table",
                f"table {tag!r} claims bytes {offset}..{offset + length} of a {len(data)}-byte file",
            )
        tables[tag] = (offset, length)
    return tables


def _parse_cmap_subtable(cmap: bytes, subtable: _Subtable) -> dict[int, int]:
    rel, fmt = subtable.offset, subtable.format
    if fmt not in SUPPORTED_CMAP_FORMATS:
        raise _refuse("unsupported-cmap-format", f"cmap format {fmt} is not supported")
    if fmt == 0:
        if rel + 262 > len(cmap):
            raise _refuse("malformed-cmap", "format 0 subtable is truncated")
        return {
            code: glyph
            for code, glyph in enumerate(struct.unpack_from(">256B", cmap, rel + 6))
            if glyph
        }
    if fmt == 6:
        if rel + 10 > len(cmap):
            raise _refuse("malformed-cmap", "format 6 subtable header is truncated")
        first = _u16(cmap, rel + 6, "cmap")
        total = _u16(cmap, rel + 8, "cmap")
        if rel + 10 + 2 * total > len(cmap):
            raise _refuse("malformed-cmap", "format 6 glyph array is truncated")
        if total == 0:
            return {}
        return {
            first + index: glyph
            for index, glyph in enumerate(struct.unpack_from(f">{total}H", cmap, rel + 10))
            if glyph and first + index <= MAX_CODE
        }
    if fmt == 4:
        return _parse_cmap4(cmap, rel)
    return _parse_cmap12(cmap, rel)


def _parse_cmap4(cmap: bytes, rel: int) -> dict[int, int]:
    if rel + 14 > len(cmap):
        raise _refuse("malformed-cmap", "format 4 header is truncated")
    length = _u16(cmap, rel + 2, "cmap")
    if length < 16 or rel + length > len(cmap):
        raise _refuse("malformed-cmap", f"format 4 declares length {length} beyond the table")
    seg_x2 = _u16(cmap, rel + 6, "cmap")
    if seg_x2 == 0 or seg_x2 % 2:
        raise _refuse("malformed-cmap", f"format 4 segCountX2 {seg_x2} is zero or odd")
    segments = seg_x2 // 2
    if 16 + 4 * seg_x2 > length:
        raise _refuse("malformed-cmap", f"format 4 segment arrays need {16 + 4 * seg_x2} bytes of {length}")
    ends = struct.unpack_from(f">{segments}H", cmap, rel + 14)
    starts = struct.unpack_from(f">{segments}H", cmap, rel + 16 + seg_x2)
    deltas = struct.unpack_from(f">{segments}h", cmap, rel + 16 + 2 * seg_x2)
    ranges_base = rel + 16 + 3 * seg_x2
    ranges = struct.unpack_from(f">{segments}H", cmap, ranges_base)
    mapping: dict[int, int] = {}
    prev_end = -1
    for index in range(segments):
        start, end = starts[index], ends[index]
        if start > end:
            continue
        if start <= prev_end:
            raise _refuse("malformed-cmap", f"format 4 segment {index} overlaps or precedes segment {index - 1}")
        prev_end = end
        # U+FFFF is a noncharacter and the format 4 terminator segment ends there, so it is never mapped.
        for code in range(start, min(end, MAX_CODE - 1) + 1):
            if ranges[index] == 0:
                glyph = (code + deltas[index]) & 0xFFFF
            else:
                address = ranges_base + 2 * index + ranges[index] + 2 * (code - start)
                if address + 2 > rel + length:
                    raise _refuse("malformed-cmap", "format 4 glyphIdArray index leaves the subtable")
                glyph = struct.unpack_from(">H", cmap, address)[0]
                if glyph:
                    glyph = (glyph + deltas[index]) & 0xFFFF
            if glyph:
                mapping[code] = glyph
    return mapping


def _parse_cmap12(cmap: bytes, rel: int) -> dict[int, int]:
    if rel + 16 > len(cmap):
        raise _refuse("malformed-cmap", "format 12 header is truncated")
    length = _u32(cmap, rel + 4, "cmap")
    if length < 16 or rel + length > len(cmap):
        raise _refuse("malformed-cmap", f"format 12 declares length {length} beyond the table")
    groups = _u32(cmap, rel + 12, "cmap")
    if 16 + 12 * groups > length:
        raise _refuse("malformed-cmap", "format 12 group array is truncated")
    mapping: dict[int, int] = {}
    prev_end = -1
    for index in range(groups):
        offset = rel + 16 + 12 * index
        start, end, first = struct.unpack_from(">III", cmap, offset)
        if start > end:
            raise _refuse("malformed-cmap", f"format 12 group {index} starts after it ends")
        if start <= prev_end:
            raise _refuse("malformed-cmap", f"format 12 group {index} overlaps or precedes group {index - 1}")
        prev_end = end
        if end > 0x10FFFF:
            raise _refuse("malformed-cmap", f"format 12 group {index} ends beyond U+10FFFF")
        for code in range(start, min(end, MAX_CODE) + 1):
            glyph = first + (code - start)
            if glyph > MAX_CODE:
                raise _refuse("malformed-cmap", f"format 12 group {index} yields glyph {glyph} beyond 16 bits")
            if glyph:
                mapping[code] = glyph
    return mapping


def _parse_simple_glyph(glyf: bytes, start: int, end: int, contours: int, gid: int) -> list[list[tuple]]:
    if contours == 0:
        return []
    pos = start + 10
    if pos + 2 * contours + 2 > end:
        raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in its contour ends")
    ends = struct.unpack_from(f">{contours}H", glyf, pos)
    pos += 2 * contours
    # Every TrueType contour holds at least one point, so end indices strictly increase.
    previous = -1
    for last in ends:
        if last <= previous:
            raise _refuse(
                "malformed-glyph",
                f"simple glyph {gid} endPts are not strictly increasing ({previous} then {last})",
            )
        previous = last
    point_total = ends[-1] + 1
    instructions = _u16(glyf, pos, "glyf")
    pos += 2 + instructions
    if pos > end:
        raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in its instructions")

    flags: list[int] = []
    while len(flags) < point_total:
        if pos >= end:
            raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in its point flags")
        flag = glyf[pos]
        pos += 1
        flags.append(flag)
        if flag & _REPEAT:
            if pos >= end:
                raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in a flag repeat")
            repeat = glyf[pos]
            pos += 1
            if len(flags) + repeat > point_total:
                raise _refuse("malformed-glyph", f"simple glyph {gid} repeats flags past the point count")
            flags.extend([flag] * repeat)

    xs: list[int] = []
    for flag in flags:
        if flag & _X_SHORT:
            if pos >= end:
                raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in x coordinates")
            value = glyf[pos]
            pos += 1
            xs.append(value if flag & _X_SAME else -value)
        elif flag & _X_SAME:
            xs.append(0)
        else:
            if pos + 2 > end:
                raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in x coordinates")
            xs.append(_s16(glyf, pos, "glyf"))
            pos += 2

    ys: list[int] = []
    for flag in flags:
        if flag & _Y_SHORT:
            if pos >= end:
                raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in y coordinates")
            value = glyf[pos]
            pos += 1
            ys.append(value if flag & _Y_SAME else -value)
        elif flag & _Y_SAME:
            ys.append(0)
        else:
            if pos + 2 > end:
                raise _refuse("malformed-glyph", f"simple glyph {gid} is truncated in y coordinates")
            ys.append(_s16(glyf, pos, "glyf"))
            pos += 2

    points: list[tuple[int, int, bool]] = []
    x = y = 0
    for dx, dy, flag in zip(xs, ys, flags, strict=True):
        x += dx
        y += dy
        points.append((x, y, bool(flag & _ON_CURVE)))

    out: list[list[tuple]] = []
    first = 0
    for last in ends:
        if last >= len(points):
            raise _refuse("malformed-glyph", f"simple glyph {gid} endPts entry {last} exceeds the point count")
        out.append(points[first : last + 1])
        first = last + 1
    # The final end index must name the final point.  The flag loop already sizes
    # points to ends[-1] + 1, so this is a fail-closed invariant, not a new input rule.
    if first != len(points):
        raise _refuse("malformed-glyph", f"simple glyph {gid} contours cover {first} of {len(points)} points")
    return out


# ---------------------------------------------------------------------------
# Outlines: font units -> 26.6, exact rational flattening -> integer edges
# ---------------------------------------------------------------------------


def _to26_6(value: int | Fraction, ppem: int, units_per_em: int) -> int:
    """Scale font units to 26.6 pixels: floor(value * ppem * 64 / upem + 1/2).

    Ties round toward positive infinity.  The arithmetic is exact rational
    arithmetic rounded exactly once, so every host computes the same integer.
    """
    if type(value) is int and units_per_em > 0:
        # floor(v * ppem * 64 / upem + 1/2) == floor((2 * v * ppem * 64 + upem) / (2 * upem))
        return (2 * value * ppem * 64 + units_per_em) // (2 * units_per_em)
    rational = value if isinstance(value, Fraction) else Fraction(value, 1)
    return math.floor(rational * ppem * 64 / units_per_em + Fraction(1, 2))


def _midpoint(a: tuple, b: tuple) -> tuple[Fraction, Fraction]:
    """Exact midpoint of two points: ints or Fractions in, Fractions out, never floats."""
    return Fraction(a[0] + b[0], 2), Fraction(a[1] + b[1], 2)


def _round26_6(value: int | Fraction) -> int:
    """Round one exact 26.6 coordinate to an integer: floor(value + 1/2), ties toward +infinity.

    Applied once to each flattened vertex, after all rational arithmetic.  A float
    here is a programming error, so it is rejected rather than rounded.
    """
    if isinstance(value, int):
        return value
    if not isinstance(value, Fraction):
        raise TypeError(f"26.6 coordinate must be an int or Fraction, not {type(value).__name__}")
    return math.floor(value + Fraction(1, 2))


def _scaled_midpoint(a: tuple, b: tuple) -> tuple[int, int]:
    """Exact midpoint of two scaled-integer points (see _SCALE_BITS: the sums are even)."""
    return (a[0] + b[0]) >> 1, (a[1] + b[1]) >> 1


def _expand_contour(points: list[tuple], midpoint=_midpoint) -> list[tuple]:
    """Expand one contour into line/quad segments, adding implied midpoints.

    Segments are ``("L", a, b)`` or ``("Q", a, control, b)`` in exact 26.6
    coordinates (ints or Fractions).  The first on-curve point anchors the
    contour; consecutive off-curve points imply an on-curve midpoint; a fully
    off-curve contour starts at the midpoint of its last and first points.
    """
    if len(points) < 2:
        return []
    on_curve = [index for index, point in enumerate(points) if point[2]]
    if on_curve:
        pivot = on_curve[0]
        points = points[pivot:] + points[:pivot]
    else:
        first, last = points[0], points[-1]
        mid = midpoint(first, last)
        points = [(mid[0], mid[1], True), *points]

    segments: list[tuple] = []
    cursor = (points[0][0], points[0][1])
    start = cursor
    pending: tuple | None = None
    for x, y, on in points[1:] + [points[0]]:
        if on:
            if pending is None:
                if (x, y) != cursor:
                    segments.append(("L", cursor, (x, y)))
            else:
                segments.append(("Q", cursor, pending, (x, y)))
            cursor = (x, y)
            pending = None
        else:
            control = (x, y)
            if pending is not None:
                implied = midpoint(pending, control)
                segments.append(("Q", cursor, pending, implied))
                cursor = implied
            pending = control
    if pending is not None:
        segments.append(("Q", cursor, pending, start))
    elif cursor != start:
        segments.append(("L", cursor, start))
    return segments


def _flatten_quad(a: tuple, control: tuple, b: tuple, depth: int, out: list[tuple]) -> None:
    """Append the flattened points of one quadratic (excluding ``a``) to ``out``.

    Exact rational de Casteljau halving: the second difference shrinks 4x per
    level, so recursion terminates at the flatness threshold or the hard depth
    bound, whichever comes first.  No floating point participates.
    """
    second_x = a[0] - 2 * control[0] + b[0]
    second_y = a[1] - 2 * control[1] + b[1]
    if depth >= MAX_CURVE_DEPTH or abs(second_x) + abs(second_y) <= FLATNESS:
        out.append(b)
        return
    left_control = _midpoint(a, control)
    right_control = _midpoint(control, b)
    middle = _midpoint(left_control, right_control)
    _flatten_quad(a, left_control, middle, depth + 1, out)
    _flatten_quad(middle, right_control, b, depth + 1, out)


def _flatten_quad_scaled(a: tuple, control: tuple, b: tuple, depth: int, out: list[tuple]) -> None:
    """_flatten_quad on scaled-integer points: the same halvings, comparisons and depth bound."""
    second_x = a[0] - 2 * control[0] + b[0]
    second_y = a[1] - 2 * control[1] + b[1]
    if depth >= MAX_CURVE_DEPTH or abs(second_x) + abs(second_y) <= _SCALED_FLATNESS:
        out.append(b)
        return
    left_control = ((a[0] + control[0]) >> 1, (a[1] + control[1]) >> 1)
    right_control = ((control[0] + b[0]) >> 1, (control[1] + b[1]) >> 1)
    middle = ((left_control[0] + right_control[0]) >> 1, (left_control[1] + right_control[1]) >> 1)
    _flatten_quad_scaled(a, left_control, middle, depth + 1, out)
    _flatten_quad_scaled(middle, right_control, b, depth + 1, out)


_SCALED_FLATNESS = int(FLATNESS * (1 << _SCALE_BITS))
_SCALED_HALF = 1 << (_SCALE_BITS - 1)


@dataclass(frozen=True)
class _Raster:
    """One planned glyph: pixel box ``(left, bottom, right, top)`` and edges."""

    edges: tuple[tuple[int, int, int, int], ...]
    left: int
    bottom: int
    right: int
    top: int

    @property
    def width(self) -> int:
        return self.right - self.left

    @property
    def height(self) -> int:
        return self.top - self.bottom


_EMPTY_RASTER = _Raster(edges=(), left=0, bottom=0, right=0, top=0)


def _plan_raster(contours: list[list[tuple]], ppem: int, units_per_em: int) -> _Raster:
    """Scale, flatten, and bound one outline at the given size.

    Scaling and flattening stay exact; each flattened vertex is then rounded once
    by ``_round26_6`` (floor(v + 1/2), ties toward +infinity) before edges form.
    The bounding box uses the flattened-and-rounded outline, which stays within
    ``FLATNESS/8 + 1/2`` 26.6 units of the true curve -- far below the 4-unit
    offset of the first sub-sample centre -- so the grid can never clip a
    sub-sample that would have been covered (see the specification).
    """
    edges: list[tuple[int, int, int, int]] = []
    min_x = min_y = None
    max_x = max_y = None
    for contour in contours:
        scaled = [
            (_to26_6(x, ppem, units_per_em) << _SCALE_BITS,
             _to26_6(y, ppem, units_per_em) << _SCALE_BITS, on)
            for x, y, on in contour
        ]
        segments = _expand_contour(scaled, _scaled_midpoint)
        chain: list[tuple[int, int]] = []
        for segment in segments:
            if segment[0] == "L":
                raw_points = [segment[1], segment[2]]
            else:
                flat: list[tuple] = []
                _flatten_quad_scaled(segment[1], segment[2], segment[3], 0, flat)
                raw_points = [segment[1], *flat]
            # _round26_6 on the scaled value: floor(v + 1/2), ties toward +infinity.
            points = [((x + _SCALED_HALF) >> _SCALE_BITS, (y + _SCALED_HALF) >> _SCALE_BITS)
                      for x, y in raw_points]
            if chain and points and points[0] == chain[-1]:
                chain.extend(points[1:])
            else:
                chain.extend(points)
        if not chain:
            continue
        for point in chain:
            x, y = point
            min_x = x if min_x is None else min(min_x, x)
            max_x = x if max_x is None else max(max_x, x)
            min_y = y if min_y is None else min(min_y, y)
            max_y = y if max_y is None else max(max_y, y)
        for first, second in zip(chain, chain[1:], strict=False):
            if first != second:
                edges.append((first[0], first[1], second[0], second[1]))
    if min_x is None or max_x is None or min_y is None or max_y is None:
        return _EMPTY_RASTER
    return _Raster(
        edges=tuple(edges),
        left=min_x // 64,
        right=-((-max_x) // 64),
        bottom=min_y // 64,
        top=-((-max_y) // 64),
    )


# ---------------------------------------------------------------------------
# Rasterization: 8x8 supersampled non-zero winding, 4-bit output
# ---------------------------------------------------------------------------


def _rasterize(raster: _Raster, embolden_x: int = 0, embolden_y: int = 0) -> tuple[int, int, tuple[int, ...]]:
    """Rasterize one planned glyph into row-major 4-bit alpha samples.

    Returns ``(width, height, samples)``; a degenerate box or edge-free outline
    yields a zero-area glyph (empty samples), which the public reader reports
    as present-but-unmapped exactly like a space.

    ``embolden_x``/``embolden_y`` (whole sub-samples) widen every covered run
    rightwards and every covered sub-scanline upwards on the 8x8 grid before the
    coverage count; the caller has already grown the box to hold the extra ink
    (specification section 3, rule 10). Zero leaves the output unchanged.
    """
    width, height = raster.width, raster.height
    if width <= 0 or height <= 0 or not raster.edges:
        return 0, 0, ()
    left26 = raster.left * 64
    top26 = raster.top * 64
    sub_columns = width * SUPERSAMPLE
    sub_rows: list[int] = []
    for row in range(height):
        for step in range(SUPERSAMPLE):
            # Sub-scanline centre, mirrored from the y-up outline into the
            # top-down bitmap grid: rows are 64 units, centres at +4 of each
            # SUPERSAMPLE-th slice.
            y = top26 - (row * SUPERSAMPLE + step) * SUB_PIXEL - SUB_PIXEL // 2
            # Each crossing is the exact rational numer/den (den > 0, local 26.6 units).  It sorts
            # on the integer floor(numer * 2**32 / den): two distinct rationals with denominators
            # below 2**16 differ by more than 2**-32, so their keys differ in the same order, and
            # equal rationals get equal keys.  A row with a larger denominator sorts on Fractions.
            # The sub-column bounds are exact integer floor divisions.
            crossings: list[tuple[int, int, int, int]] = []
            exact_keys = True
            sub_rows.append(0)
            for x0, y0, x1, y1 in raster.edges:
                if y0 == y1:
                    continue
                if y0 <= y < y1:
                    direction = 1
                elif y1 <= y < y0:
                    direction = -1
                else:
                    continue
                numer = x0 * (y1 - y0) + (y - y0) * (x1 - x0)
                den = y1 - y0
                if den < 0:
                    numer, den = -numer, -den
                numer -= left26 * den
                if den >= 1 << 16:
                    exact_keys = False
                crossings.append(((numer << 32) // den, direction, numer, den))
            if not crossings:
                continue
            if exact_keys:
                crossings.sort(key=lambda entry: (entry[0], entry[1]))
            else:
                crossings.sort(key=lambda entry: (Fraction(entry[2], entry[3]), entry[1]))
            bits = 0
            winding = 0
            for index, (_, direction, numer, den) in enumerate(crossings):
                winding += direction
                if winding == 0 or index + 1 >= len(crossings):
                    continue
                nxt_numer, nxt_den = crossings[index + 1][2], crossings[index + 1][3]
                # Sub-column centres are 8*j + 4 (local 26.6); keep strictly
                # inside the active span so shared edges never double-count.
                # j_min = floor((position - 4) / 8) + 1 and
                # j_max = -floor((4 - next) / 8) - 1, for position = numer / den.
                j_min = (numer - (SUB_PIXEL // 2) * den) // (SUB_PIXEL * den) + 1
                j_max = -(((SUB_PIXEL // 2) * nxt_den - nxt_numer) // (SUB_PIXEL * nxt_den)) - 1
                if j_max < j_min:
                    continue
                j_min = max(j_min, 0)
                j_max = min(j_max, sub_columns - 1)
                if j_max >= j_min:
                    bits |= ((1 << (j_max - j_min + 1)) - 1) << j_min
            sub_rows[-1] = bits
    if embolden_x:
        mask = (1 << sub_columns) - 1
        widened = []
        for bits in sub_rows:
            grown = bits
            for shift in range(1, embolden_x + 1):
                grown |= bits << shift
            widened.append(grown & mask)
        sub_rows = widened
    if embolden_y:
        raised = []
        for index in range(len(sub_rows)):
            grown = 0
            for below in sub_rows[index : index + embolden_y + 1]:
                grown |= below
            raised.append(grown)
        sub_rows = raised
    counts = [0] * (width * height)
    for index, bits in enumerate(sub_rows):
        row = index // SUPERSAMPLE
        for column in range(width):
            active = (bits >> (column * SUPERSAMPLE)) & 0xFF
            if active:
                counts[row * width + column] += active.bit_count()
    scale = SUPERSAMPLE * SUPERSAMPLE
    samples = tuple((count * 15 + 32) // scale for count in counts)
    return width, height, samples


def _trim_to_ink(
    left: int, top: int, width: int, height: int, samples: tuple[int, ...]
) -> tuple[int, int, int, int, tuple[int, ...]]:
    """Cut a rasterized image to its inked columns and rows (specification section 3, rule 15).

    ``left`` and ``top`` are the image's left column and top row in pixels from the pen and the
    baseline (y up); they move by the columns and rows cut, so every kept sample lands on the same
    pixel. An image with no nonzero sample becomes the zero-area ``(0, 0, 0, 0, ())``.
    """
    columns = [column for column in range(width) if any(samples[column::width])]
    if not columns:
        return 0, 0, 0, 0, ()
    rows = [row for row in range(height) if any(samples[row * width:(row + 1) * width])]
    first_column, last_column = columns[0], columns[-1] + 1
    first_row, last_row = rows[0], rows[-1] + 1
    trimmed = tuple(
        samples[row * width + column]
        for row in range(first_row, last_row)
        for column in range(first_column, last_column)
    )
    return left + first_column, top - first_row, last_column - first_column, last_row - first_row, trimmed


# ---------------------------------------------------------------------------
# Conversion pipeline
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Conversion:
    """Everything one successful conversion produced."""

    image: bytes
    glyphs: tuple[pgf_writer.Glyph, ...]
    manifest: dict
    ppem: int
    codes: tuple[int, int]


def parse_code_range(spec: str) -> tuple[int, int]:
    """Parse ``CODE`` or ``START-END`` (hex with ``0x`` or decimal) into a range."""
    text = spec.strip()
    if "-" in text:
        start_text, _, end_text = text.partition("-")
    else:
        start_text = end_text = text
    try:
        start = int(start_text.strip(), 0)
        end = int(end_text.strip(), 0)
    except ValueError as exc:
        raise _refuse("bad-code-range", f"{spec!r} is not a code or START-END range") from exc
    if not 0 <= start <= MAX_CODE or not 0 <= end <= MAX_CODE:
        raise _refuse("bad-code-range", f"{spec!r} leaves the 16-bit character space")
    if start > end:
        raise _refuse("bad-code-range", f"{spec!r} starts after it ends")
    return start, end


@dataclass(frozen=True)
class CodePointSet:
    """A strictly ascending code-point list from a file or a built-in mapping."""

    codes: tuple[int, ...]
    sha256: str
    #: The file leaf name or built-in mapping id; the manifest never records a host path.
    source: str


def load_code_points(path: Path) -> CodePointSet:
    """Read one code point per line (``0x41``, ``U+0041`` or decimal); ``#`` starts a comment.

    The ``0x`` and ``U+`` prefixes and the hex digits are accepted in either case.

    The list must be strictly ascending, so a set has exactly one reading and the
    output is independent of how the file was written.
    """
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise _refuse("bad-codepoint-list", f"cannot read {path.name}: {exc}") from exc
    try:
        text = data.decode("ascii")
    except UnicodeDecodeError as exc:
        raise _refuse("bad-codepoint-list", f"{path.name} is not plain ASCII text") from exc
    codes: list[int] = []
    for number, raw in enumerate(text.splitlines(), start=1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        token = line.upper()
        try:
            if token.startswith("U+") or token.startswith("0X"):
                value = int(token[2:], 16)
            else:
                value = int(token, 10)
        except ValueError as exc:
            raise _refuse(
                "bad-codepoint-list", f"{path.name} line {number}: {line!r} is not a code point"
            ) from exc
        if not 0 <= value <= MAX_CODE:
            raise _refuse(
                "bad-codepoint-list", f"{path.name} line {number}: {line!r} leaves the 16-bit character space"
            )
        if codes and value <= codes[-1]:
            raise _refuse(
                "codepoints-unsorted",
                f"{path.name} line {number}: U+{value:04X} does not follow U+{codes[-1]:04X}; "
                "list code points in ascending order without repeats",
            )
        codes.append(value)
    if not codes:
        raise _refuse("empty-codepoint-set", f"{path.name} lists no code points")
    return CodePointSet(codes=tuple(codes), sha256=hashlib.sha256(data).hexdigest(), source=path.name)


def _jis_x_0208_rows(rows: range) -> tuple[int, ...]:
    """Decode assigned JIS X 0208 cells through Python's standard EUC-JP table."""
    codes: list[int] = []
    for row in rows:
        for cell in range(1, 95):
            try:
                character = bytes((row + 0xA0, cell + 0xA0)).decode("euc_jp")
            except UnicodeDecodeError:
                continue
            except LookupError as exc:
                raise _refuse("japanese-codec-unavailable", "Python's euc_jp codec is unavailable") from exc
            if len(character) != 1:
                raise _refuse(
                    "japanese-mapping-invalid",
                    f"row {row:02d}, cell {cell:02d} maps to {len(character)} Unicode characters",
                )
            codes.append(ord(character))
    return tuple(codes)


def _jis_x_0201_roman_codes() -> tuple[int, ...]:
    """Decode the JIS X 0201 Roman repertoire from the standard ASCII codec."""
    try:
        return tuple(ord(character) for character in bytes(range(0x20, 0x7F)).decode("ascii"))
    except LookupError as exc:  # pragma: no cover - ASCII is a required Python codec
        raise _refuse("japanese-codec-unavailable", "Python's ascii codec is unavailable") from exc


def _jis_x_0201_half_width_katakana_codes() -> tuple[int, ...]:
    """Decode JIS X 0201 half-width katakana through the standard EUC-JP codec."""
    codes: list[int] = []
    for value in range(0xA1, 0xE0):
        try:
            character = bytes((0x8E, value)).decode("euc_jp")
        except UnicodeDecodeError as exc:
            raise _refuse(
                "japanese-mapping-invalid",
                f"JIS X 0201 half-width byte 0x{value:02X} is unassigned in Python's euc_jp codec",
            ) from exc
        except LookupError as exc:  # pragma: no cover - euc_jp is a standard Python codec
            raise _refuse("japanese-codec-unavailable", "Python's euc_jp codec is unavailable") from exc
        if len(character) != 1:
            raise _refuse(
                "japanese-mapping-invalid",
                f"JIS X 0201 half-width byte 0x{value:02X} maps to {len(character)} Unicode characters",
            )
        codes.append(ord(character))
    return tuple(codes)


def jis_x_0208_japanese_code_points() -> CodePointSet:
    """Return the Japanese project-font repertoire as one pinned sparse set.

    This combines JIS X 0201 Roman (95 ASCII code points) and half-width
    katakana (63 code points) with JIS X 0208 rows 1..8 (524 assigned
    non-kanji code points) and rows 16..47 (2,965 level-1 kanji). Python's
    built-in ASCII and EUC-JP codecs supply the standard mappings; no vendor
    table is downloaded. A canonical digest makes mapping drift a named refusal.
    """
    nonkanji = set(_jis_x_0208_rows(range(1, 9)))
    level1 = set(_jis_x_0208_rows(range(16, 48)))
    roman = set(_jis_x_0201_roman_codes())
    half_width_katakana = set(_jis_x_0201_half_width_katakana_codes())
    if (
        len(nonkanji) != 524
        or len(level1) != 2965
        or roman != set(range(0x20, 0x7F))
        or half_width_katakana != set(range(0xFF61, 0xFFA0))
    ):
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in tables produced {len(nonkanji)} JIS X 0208 non-kanji, "
            f"{len(level1)} level-1 kanji, {len(roman)} JIS X 0201 Roman, and "
            f"{len(half_width_katakana)} half-width katakana code points; expected 524, 2965, 95, and 63",
        )
    codes = tuple(sorted(nonkanji | level1 | roman | half_width_katakana))
    if len(codes) != 3647:
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in tables produced {len(codes)} unique code points; expected 3647",
        )
    canonical = "".join(f"U+{code:04X}\n" for code in codes).encode("ascii")
    digest = hashlib.sha256(canonical).hexdigest()
    if digest != JAPANESE_CODE_POINTS_SHA256:
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in code-point mapping SHA-256 is {digest}, expected {JAPANESE_CODE_POINTS_SHA256}",
        )
    return CodePointSet(codes=codes, sha256=digest, source="builtin:jis-x-0208-jis-x-0201-japanese")


def latin_1_text_code_points() -> CodePointSet:
    """Return the Latin project-font repertoire as one pinned sparse set.

    This combines ASCII U+0020-007E (95 code points), Latin-1 Supplement
    U+00A0-00FF (96 code points), Latin Extended-A U+0100-017F (128 code points),
    and common punctuation/symbols (U+2010-2027, U+2030, U+2039-203A, U+20AC,
    U+2122; 29 code points), totaling 348 code points. A canonical digest makes
    mapping drift a named refusal.
    """
    ascii_codes = set(range(0x20, 0x7F))
    latin1_supp = set(range(0xA0, 0x0100))
    latin_ext_a = set(range(0x0100, 0x0180))
    common_symbols = set(range(0x2010, 0x2028)) | {0x2030, 0x2039, 0x203A, 0x20AC, 0x2122}
    codes = tuple(sorted(ascii_codes | latin1_supp | latin_ext_a | common_symbols))
    if len(codes) != 348:
        raise _refuse(
            "latin-mapping-invalid",
            f"the built-in tables produced {len(codes)} unique code points; expected 348",
        )
    canonical = "".join(f"U+{code:04X}\n" for code in codes).encode("ascii")
    digest = hashlib.sha256(canonical).hexdigest()
    if digest != LATIN_CODE_POINTS_SHA256:
        raise _refuse(
            "latin-mapping-invalid",
            f"the built-in code-point mapping SHA-256 is {digest}, expected {LATIN_CODE_POINTS_SHA256}",
        )
    return CodePointSet(codes=codes, sha256=digest, source="builtin:latin-1-text")


#: The Unicode blocks of the Latin text set (#2005, #1300): every code point of these blocks that the
#: face being converted draws. The reason for each block, and for the blocks left out, is in
#: docs/cleanroom/PGF_CONVERTER_SPEC.md.
LATIN_TEXT_BLOCKS: tuple[tuple[str, int, int], ...] = (
    ("Basic Latin", 0x0020, 0x007E),
    ("Latin-1 Supplement", 0x00A0, 0x00FF),
    ("Latin Extended-A", 0x0100, 0x017F),
    ("Spacing Modifier Letters", 0x02B0, 0x02FF),
    ("General Punctuation", 0x2000, 0x206F),
    ("Letterlike Symbols", 0x2100, 0x214F),
)
#: Single-byte code pages whose characters the Latin text set also holds, as far as the face draws
#: them: the Windows code pages of European text (Central European, Cyrillic, Western, Turkish and
#: Baltic), ISO 8859-16 for Romanian and the Macintosh Cyrillic set (#1300).
LATIN_TEXT_CODE_PAGES: tuple[str, ...] = (
    "cp1250", "cp1251", "cp1252", "cp1254", "cp1257", "iso8859_16", "mac_cyrillic",
)


def _code_page_characters(codec: str) -> set[int]:
    """The printable characters of a single-byte code page, through Python's standard codec."""
    codes: set[int] = set()
    for byte in range(0x20, 0x100):
        try:
            character = bytes((byte,)).decode(codec)
        except UnicodeDecodeError:
            continue
        except LookupError as exc:  # pragma: no cover - these are standard Python codecs
            raise _refuse("latin-codec-unavailable", f"Python's {codec} codec is unavailable") from exc
        code = ord(character)
        if code >= 0x20 and not 0x7F <= code <= 0x9F and not 0xE000 <= code <= 0xF8FF:
            codes.add(code)
    return codes


def _drawn_in_blocks(blocks: tuple[tuple[str, int, int], ...], draws: Callable[[int], bool]) -> set[int]:
    """Every code point of ``blocks`` that ``draws`` accepts."""
    return {code for _, first, last in blocks for code in range(first, last + 1) if draws(code)}


def _set_from(codes: set[int], source: str) -> CodePointSet:
    ordered = tuple(sorted(codes))
    canonical = "".join(f"U+{code:04X}\n" for code in ordered).encode("ascii")
    return CodePointSet(codes=ordered, sha256=hashlib.sha256(canonical).hexdigest(), source=source)


#: General categories of invisible characters the Latin text set leaves out: format controls and
#: the line and paragraph separators.
_NOT_DRAWN_CATEGORIES = frozenset({"Cf", "Zl", "Zp"})


def latin_cyrillic_text_code_points(draws: Callable[[int], bool]) -> CodePointSet:
    """Return the project Latin repertoire: the Latin text blocks as far as the face draws them.

    :data:`LATIN_TEXT_BLOCKS` names public Unicode blocks (Latin, Cyrillic, punctuation and
    symbols) and :data:`LATIN_TEXT_CODE_PAGES` public code pages; the set is every code point in
    them that ``draws`` (the face's own character map) accepts, so it depends on no console font.
    Invisible format controls and separators (Unicode general categories Cf, such as the
    bidirectional marks, Zl and Zp, the line and paragraph separators U+2028 and U+2029) are left
    out, except the soft hyphen U+00AD that Latin-1 text writes. The set's digest is recorded in
    the manifest.
    """
    codes = _drawn_in_blocks(LATIN_TEXT_BLOCKS, draws)
    for codec in LATIN_TEXT_CODE_PAGES:
        codes |= {code for code in _code_page_characters(codec) if draws(code)}
    codes = {code for code in codes if code == 0x00AD or unicodedata.category(chr(code)) not in _NOT_DRAWN_CATEGORIES}
    if not set(range(0x20, 0x7F)) <= codes:
        raise _refuse("latin-mapping-invalid", "the face does not draw all of printable ASCII")
    return _set_from(codes, "builtin:latin-text-blocks")


def _cp932_double_byte_codes() -> tuple[int, ...]:
    """Decode every assigned CP932 double-byte code through Python's standard table.

    The user-defined area (lead bytes 0xF0-0xF9, Unicode Private Use) is left out: it has no
    standard character, so no font can draw it.
    """
    codes: set[int] = set()
    for lead in (*range(0x81, 0xA0), *range(0xE0, 0xFD)):
        for trail in (*range(0x40, 0x7F), *range(0x80, 0xFD)):
            try:
                character = bytes((lead, trail)).decode("cp932")
            except UnicodeDecodeError:
                continue
            except LookupError as exc:  # pragma: no cover - cp932 is a standard Python codec
                raise _refuse("japanese-codec-unavailable", "Python's cp932 codec is unavailable") from exc
            if len(character) != 1:
                raise _refuse(
                    "japanese-mapping-invalid",
                    f"CP932 0x{lead:02X}{trail:02X} maps to {len(character)} Unicode characters",
                )
            if not 0xE000 <= ord(character) <= 0xF8FF:
                codes.add(ord(character))
    return tuple(sorted(codes))


#: The Unicode blocks of the Japanese text set beyond JIS X 0208, CP932 and JIS X 0213 (#1300): every
#: code point of these blocks that the stand-in's faces draw. The reason for each block, and for the
#: blocks left out, is in docs/cleanroom/PGF_CONVERTER_SPEC.md.
JAPANESE_TEXT_BLOCKS: tuple[tuple[str, int, int], ...] = (
    ("Latin Extended-A", 0x0100, 0x017F),
    ("Superscripts and Subscripts", 0x2070, 0x209F),
    ("Combining Diacritical Marks for Symbols", 0x20D0, 0x20FF),
    ("Letterlike Symbols", 0x2100, 0x214F),
    ("Number Forms", 0x2150, 0x218F),
    ("Arrows", 0x2190, 0x21FF),
    ("Miscellaneous Technical", 0x2300, 0x23FF),
    ("Enclosed Alphanumerics", 0x2460, 0x24FF),
    ("Box Drawing", 0x2500, 0x257F),
    ("Block Elements", 0x2580, 0x259F),
    ("Geometric Shapes", 0x25A0, 0x25FF),
    ("Dingbats", 0x2700, 0x27BF),
    ("CJK Radicals Supplement", 0x2E80, 0x2EFF),
    ("Kangxi Radicals", 0x2F00, 0x2FDF),
    ("Hiragana", 0x3040, 0x309F),
    ("Katakana", 0x30A0, 0x30FF),
    ("Katakana Phonetic Extensions", 0x31F0, 0x31FF),
    ("Enclosed CJK Letters and Months", 0x3200, 0x32FF),
    ("CJK Compatibility", 0x3300, 0x33FF),
    ("CJK Unified Ideographs Extension A", 0x3400, 0x4DBF),
    ("CJK Unified Ideographs", 0x4E00, 0x9FFF),
    ("Alphabetic Presentation Forms", 0xFB00, 0xFB4F),
    ("CJK Compatibility Forms", 0xFE30, 0xFE4F),
)


def jis_x_0213_code_points() -> tuple[int, ...]:
    """Every character of JIS X 0213:2004 in the 16-bit range, through Python's ``shift_jis_2004``.

    Both planes, as Shift_JIS-2004 encodes them (lead bytes 0x81-0x9F and 0xE0-0xFC). A cell that
    maps to a sequence of two code points (a kana or letter with a combining mark) has no single
    code and is left out, as is a character past U+FFFF, which a PGF character code cannot name.
    A canonical digest makes mapping drift a named refusal.
    """
    codes: set[int] = set()
    for lead in (*range(0x81, 0xA0), *range(0xE0, 0xFD)):
        for trail in (*range(0x40, 0x7F), *range(0x80, 0xFD)):
            try:
                character = bytes((lead, trail)).decode("shift_jis_2004")
            except UnicodeDecodeError:
                continue
            except LookupError as exc:  # pragma: no cover - shift_jis_2004 is a standard Python codec
                raise _refuse("japanese-codec-unavailable", "Python's shift_jis_2004 codec is unavailable") from exc
            if len(character) == 1 and ord(character) <= 0xFFFF:
                codes.add(ord(character))
    ordered = tuple(sorted(codes))
    canonical = "".join(f"U+{code:04X}\n" for code in ordered).encode("ascii")
    digest = hashlib.sha256(canonical).hexdigest()
    if len(ordered) != JIS_X_0213_CODE_POINT_COUNT or digest != JIS_X_0213_CODE_POINTS_SHA256:
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in JIS X 0213 table produced {len(ordered)} code points with SHA-256 {digest}; "
            f"expected {JIS_X_0213_CODE_POINT_COUNT} with {JIS_X_0213_CODE_POINTS_SHA256}",
        )
    return ordered


def japanese_text_code_points(draws: Callable[[int], bool] | None = None) -> CodePointSet:
    """Return the project Japanese repertoire (#2005, #1300).

    The pinned core is the first set (:func:`jis_x_0208_japanese_code_points`) widened to all of
    JIS X 0208 (rows 1-8 and the 6,355 kanji of levels 1 and 2 in rows 16-84), every character of
    CP932, the Shift JIS that PSP games write (its NEC and IBM extensions and its own mappings of
    six JIS cells), and the Latin-1 Supplement U+00A0-00FF that Latin text in Japanese games uses;
    a canonical digest makes mapping drift a named refusal. With ``draws`` (the stand-in's faces'
    own character maps) the set adds every character of JIS X 0213:2004
    (:func:`jis_x_0213_code_points`) and of :data:`JAPANESE_TEXT_BLOCKS` that ``draws`` accepts;
    no console font enters the rule.
    """
    first = set(jis_x_0208_japanese_code_points().codes)
    level2 = set(_jis_x_0208_rows(range(48, 85)))
    cp932 = set(_cp932_double_byte_codes())
    latin1 = set(range(0xA0, 0x100))
    if len(level2) != 3390 or len(cp932) != 7326:
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in tables produced {len(level2)} level-2 kanji and {len(cp932)} CP932 "
            "double-byte characters; expected 3390 and 7326",
        )
    codes = tuple(sorted(first | level2 | cp932 | latin1))
    if len(codes) != JAPANESE_TEXT_CODE_POINT_COUNT:
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in tables produced {len(codes)} unique code points; expected {JAPANESE_TEXT_CODE_POINT_COUNT}",
        )
    canonical = "".join(f"U+{code:04X}\n" for code in codes).encode("ascii")
    digest = hashlib.sha256(canonical).hexdigest()
    if digest != JAPANESE_TEXT_CODE_POINTS_SHA256:
        raise _refuse(
            "japanese-mapping-invalid",
            f"the built-in code-point mapping SHA-256 is {digest}, expected {JAPANESE_TEXT_CODE_POINTS_SHA256}",
        )
    if draws is None:
        return CodePointSet(codes=codes, sha256=digest, source="builtin:jis-x-0208-cp932-japanese")
    added = {code for code in jis_x_0213_code_points() if draws(code)} | _drawn_in_blocks(JAPANESE_TEXT_BLOCKS, draws)
    return _set_from(set(codes) | added, "builtin:jis-x-0208-cp932-japanese+jis-x-0213+blocks")


def _ks_x_1001_rows(rows: tuple[int, ...] | list[int] | range) -> tuple[int, ...]:
    """Decode assigned KS X 1001 cells through Python's standard EUC-KR table."""
    codes: list[int] = []
    for row in rows:
        for cell in range(1, 95):
            try:
                character = bytes((row + 0xA0, cell + 0xA0)).decode("euc_kr")
            except UnicodeDecodeError:
                continue
            except LookupError as exc:  # pragma: no cover - euc_kr is a standard Python codec
                raise _refuse("korean-codec-unavailable", "Python's euc_kr codec is unavailable") from exc
            if len(character) != 1:
                raise _refuse(
                    "korean-mapping-invalid",
                    f"row {row:02d}, cell {cell:02d} maps to {len(character)} Unicode characters",
                )
            codes.append(ord(character))
    return tuple(codes)


def ks_x_1001_korean_code_points() -> CodePointSet:
    """Return the Korean project-font repertoire as one pinned sparse set.

    This combines ASCII U+0020-007E (95 code points), assigned cells in the
    Korean text rows of KS X 1001 (rows 1..4 and 6..9; 684 points covering
    symbols, punctuation, box drawing, units, and compatibility jamo), and all
    11,172 modern Hangul syllables
    U+AC00-D7A3 (superseding the 2,350 syllables in KS X 1001 rows 16..40),
    totaling 11,951 unique code points. Roman numerals, Japanese kana, Greek,
    Cyrillic, and Hanja are outside this Korean text repertoire. A canonical
    digest makes mapping drift a named refusal.
    """
    ascii_codes = set(range(0x20, 0x7F))
    nonhanja_rows = (1, 2, 3, 4, 6, 7, 8, 9)
    ks_symbols = set(_ks_x_1001_rows(nonhanja_rows))
    hangul_syllables = set(range(0xAC00, 0xD7A4))
    if len(ascii_codes) != 95 or len(ks_symbols) != 684 or len(hangul_syllables) != 11172:
        raise _refuse(
            "korean-mapping-invalid",
            f"the built-in tables produced {len(ascii_codes)} ASCII, "
            f"{len(ks_symbols)} KS X 1001 Korean text rows, and "
            f"{len(hangul_syllables)} modern Hangul syllables; expected 95, 684, and 11172",
        )
    codes = tuple(sorted(ascii_codes | ks_symbols | hangul_syllables))
    if len(codes) != 11951:
        raise _refuse(
            "korean-mapping-invalid",
            f"the built-in tables produced {len(codes)} unique code points; expected 11951",
        )
    canonical = "".join(f"U+{code:04X}\n" for code in codes).encode("ascii")
    digest = hashlib.sha256(canonical).hexdigest()
    if digest != KOREAN_CODE_POINTS_SHA256:
        raise _refuse(
            "korean-mapping-invalid",
            f"the built-in code-point mapping SHA-256 is {digest}, expected {KOREAN_CODE_POINTS_SHA256}",
        )
    return CodePointSet(codes=codes, sha256=digest, source="builtin:ks-x-1001-hangul-syllables-korean")


@dataclass(frozen=True)
class _MetricTargets:
    ascender_px: float
    descender_px: float
    tolerance_px: float
    ppem_min: int
    ppem_max: int


#: Schema of a measured horizontal metric table (``--horizontal-metrics``, spec section 3 rule 18).
HORIZONTAL_METRICS_SCHEMA = "nk-psp-horizontal-metrics/v1"
#: The table's fields, in the order each character's list gives them.
HORIZONTAL_METRICS_FIELDS = ("advance_h_26_6", "bitmap_width", "bitmap_left")
#: Range of the per-character horizontal factor that meets a measured image width, in thousandths.
WIDTH_FACTOR_MIN = 750
WIDTH_FACTOR_MAX = 1250


@dataclass(frozen=True)
class HorizontalMetrics:
    """One slot of a measured horizontal metric table: per code, advance (26.6), image width and left (px)."""

    file_name: str
    sha256: str
    slot: str
    evidence: str
    values: dict[int, tuple[int, int, int]]


def load_horizontal_metrics(path: Path, slot: str) -> HorizontalMetrics:
    """Load one slot of a measured horizontal metric table; any malformed entry is a named refusal."""
    try:
        raw = path.read_bytes()
        document = json.loads(raw.decode("utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise _refuse("horizontal-metrics-invalid", f"cannot read {path}: {exc}") from exc
    if not isinstance(document, dict) or document.get("schema") != HORIZONTAL_METRICS_SCHEMA:
        raise _refuse("horizontal-metrics-invalid", f"schema must be {HORIZONTAL_METRICS_SCHEMA!r}")
    evidence = document.get("evidence")
    if evidence not in ("PSP-measured", "PPSSPP-derived, not PSP-measured"):
        raise _refuse("horizontal-metrics-invalid", "evidence must say PSP-measured or PPSSPP-derived, not PSP-measured")
    fields = document.get("fields")
    if not isinstance(fields, list) or tuple(
        field.get("name") if isinstance(field, dict) else None for field in fields
    ) != HORIZONTAL_METRICS_FIELDS:
        raise _refuse("horizontal-metrics-invalid", f"fields must be {', '.join(HORIZONTAL_METRICS_FIELDS)}")
    slots = document.get("slots")
    if not isinstance(slots, dict) or not isinstance(slots.get(slot), dict) or not slots[slot]:
        raise _refuse("horizontal-metrics-invalid", f"the table has no slot {slot!r}")
    values: dict[int, tuple[int, int, int]] = {}
    for key, entry in slots[slot].items():
        match = re.fullmatch(r"U\+([0-9A-F]{4,6})", key)
        if match is None:
            raise _refuse("horizontal-metrics-invalid", f"{slot}: {key!r} is not a U+XXXX code point")
        if (
            not isinstance(entry, list) or len(entry) != 3
            or any(isinstance(value, bool) or not isinstance(value, int) for value in entry)
        ):
            raise _refuse("horizontal-metrics-invalid", f"{slot} {key}: give three integers")
        advance, width, left = entry
        if not 0 <= advance <= pgf_writer.MAX_EDGE * 64 or not 0 <= width <= pgf_writer.MAX_EDGE or not -64 <= left <= 64:
            raise _refuse("horizontal-metrics-invalid", f"{slot} {key}: {entry} is out of range")
        if width == 0 and left != 0:
            raise _refuse("horizontal-metrics-invalid", f"{slot} {key}: an empty image has left 0")
        values[int(match.group(1), 16)] = (advance, width, left)
    return HorizontalMetrics(
        file_name=path.name, sha256=hashlib.sha256(raw).hexdigest(), slot=slot, evidence=str(evidence), values=values,
    )


def load_metric_targets(path: Path) -> _MetricTargets:
    """Load the metric-target policy document (schema documented in the spec)."""
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise _refuse("metric-targets-invalid", f"cannot read {path}: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise _refuse("metric-targets-invalid", f"{path} is not valid JSON: {exc}") from exc
    if not isinstance(document, dict):
        raise _refuse("metric-targets-invalid", "metric targets must be a JSON object")

    def number(key: str, default: float | None = None) -> float:
        value = document.get(key, default)
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise _refuse("metric-targets-invalid", f"{key} must be a number")
        return float(value)

    def integer(key: str, default: int) -> int:
        value = document.get(key, default)
        if isinstance(value, bool) or not isinstance(value, int):
            raise _refuse("metric-targets-invalid", f"{key} must be an integer")
        return value

    ascender = number("ascender_px")
    descender = number("descender_px")
    tolerance = number("tolerance_px", 1.0)
    ppem_min = integer("ppem_min", 4)
    ppem_max = integer("ppem_max", 64)
    if tolerance <= 0:
        raise _refuse("metric-targets-invalid", "tolerance_px must be positive")
    if ascender <= 0:
        raise _refuse("metric-targets-invalid", "ascender_px must be positive")
    if not 1 <= ppem_min <= ppem_max <= MAX_PPEM:
        raise _refuse(
            "metric-targets-invalid",
            f"ppem range {ppem_min}..{ppem_max} must sit inside 1..{MAX_PPEM}",
        )
    return _MetricTargets(ascender, descender, tolerance, ppem_min, ppem_max)


def _overshoot_zones(font: _Ttf, which: str) -> tuple[int | Fraction, int | Fraction, int | Fraction]:
    """The flat baseline, x-height and cap height of ``font`` in font units (spec section 3, rule 13).

    Measured from the font's own outlines: the lowest and highest points of ``H`` and the highest
    point of ``x``. Neither glyph needs to be in the converted code set.
    """
    edges: dict[int, list[int | Fraction]] = {}
    for code in (SNAP_CAP_REFERENCE, SNAP_X_REFERENCE):
        gid = font.glyph_id(code)
        ys = [] if gid is None else [y for contour in font.outline(gid) for _x, y, _on in contour]
        if not ys:
            raise _refuse("snap-overshoot-unavailable", f"{which} has no outline for U+{code:04X}")
        edges[code] = ys
    base = min(edges[SNAP_CAP_REFERENCE])
    cap = max(edges[SNAP_CAP_REFERENCE])
    x_height = max(edges[SNAP_X_REFERENCE])
    if not base < x_height < cap:
        raise _refuse(
            "snap-overshoot-unavailable",
            f"{which}'s flat edges do not ascend: baseline {base}, x-height {x_height}, cap height {cap}",
        )
    return base, x_height, cap


def _snap_overshoot(
    contours: list[list[tuple]],
    zones: tuple[int | Fraction, int | Fraction, int | Fraction],
    threshold: int,
    ppem: int,
    units_per_em: int,
) -> list[list[tuple]]:
    """Set each contour's overshoot of less than ``threshold``/8 px on the flat edge it passes.

    Spec section 3, rule 13: an outer contour (one no other contour of the glyph encloses) that
    rises above the baseline and whose lowest point is in the band below it, or that comes down
    below the x-height and whose highest point is in the band above the x-height or the cap
    height, has each of its points in that band moved onto the edge. Every other contour, and
    ``x``, stay as they are.
    """
    base, x_height, cap = zones
    limit = threshold * units_per_em

    def in_band(depth: int | Fraction) -> bool:
        return depth > 0 and depth * ppem * SUPERSAMPLE < limit

    boxes = [
        None if not contour else (
            min(x for x, _y, _on in contour), min(y for _x, y, _on in contour),
            max(x for x, _y, _on in contour), max(y for _x, y, _on in contour),
        )
        for contour in contours
    ]

    def enclosed(index: int) -> bool:
        box = boxes[index]
        assert box is not None
        return any(
            other is not None and other != box and other[0] <= box[0] and other[1] <= box[1]
            and other[2] >= box[2] and other[3] >= box[3]
            for other_index, other in enumerate(boxes) if other_index != index
        )

    snapped: list[list[tuple]] = []
    for index, contour in enumerate(contours):
        box = boxes[index]
        if box is None or enclosed(index):
            snapped.append(contour)
            continue
        _left, low, _right, high = box
        below = high > base and in_band(base - low)
        top = None if low >= x_height else next(
            (edge for edge in (x_height, cap) if in_band(high - edge)), None)
        if not below and top is None:
            snapped.append(contour)
            continue
        moved: list[tuple] = []
        for x, y, on in contour:
            if below and in_band(base - y):
                y = base
            elif top is not None and in_band(y - top):
                y = top
            moved.append((x, y, on))
        snapped.append(moved)
    return snapped


class _Planner:
    """Builds glyph plans and metric-target searches for one font and code list.

    The code list is ascending and may be sparse: its span can be far wider than the
    number of glyphs it names.
    """

    def __init__(
        self,
        font: _Ttf,
        codes: list[int] | tuple[int, ...],
        *,
        baseline_ellipsis: bool = False,
        fallback: _Ttf | None = None,
        snap_overshoot: int = 0,
        scale_x: int = SCALE_X_NEUTRAL,
        fit_em: bool = False,
    ) -> None:
        self.font = font
        #: ``--scale-x`` as an exact ratio (spec section 3, rule 14); 1 leaves every outline as read.
        self.scale_x = Fraction(scale_x, SCALE_X_NEUTRAL)
        #: ``--fit-em`` (spec section 3, rule 17): the horizontal factor of each code whose glyph is
        #: wider than the em, so that it fits the em; codes absent here keep their width.
        self.fit: dict[int, Fraction] = {}
        #: Per-code horizontal factors chosen to meet a measured image width (rule 18).
        self.width_factor: dict[int, Fraction] = {}
        #: ``--snap-overshoot`` threshold in sub-samples (0: off) and each drawing font's flat
        #: edges, keyed by the font object's identity (spec section 3, rule 13).
        self.snap_overshoot = snap_overshoot
        self.snap_zones: dict[int, tuple[int | Fraction, int | Fraction, int | Fraction]] = {}
        self.fallback = fallback
        self.codes = tuple(codes)
        self.outline_shift: dict[int, int] = {}
        #: Horizontal outline shifts in 26.6 at the conversion's ppem (``--digit-advance`` centring).
        self.shift_x_26_6: dict[int, int] = {}
        gids: dict[int, int] = {}
        #: The code points the fallback font draws, ascending; empty without a fallback.
        self.fallback_codes: tuple[int, ...] = ()
        from_fallback: list[int] = []
        for code in self.codes:
            gid = font.glyph_id(code)
            if gid is None and fallback is not None:
                gid = fallback.glyph_id(code)
                if gid is not None:
                    from_fallback.append(code)
            if gid is None:
                where = "the font's character map" if fallback is None else "either font's character map"
                raise _refuse("missing-code-point", f"U+{code:04X} has no glyph in {where}")
            gids[code] = gid
        self.gids = gids
        self.fallback_codes = tuple(from_fallback)
        self._fallback_set = frozenset(from_fallback)
        self._rasters: dict[int, dict[int, _Raster]] = {}
        if baseline_ellipsis:
            self.outline_shift[ELLIPSIS_CODE] = self._ellipsis_shift()
        if snap_overshoot:
            self.snap_zones[id(font)] = _overshoot_zones(font, "the font")
            if fallback is not None and self.fallback_codes:
                self.snap_zones[id(fallback)] = _overshoot_zones(fallback, "the fallback font")
        if fit_em:
            # Measured before any factor is set: the glyph as --scale-x alone would draw it.
            for code in self.codes:
                upem = self.font_for(code).units_per_em
                xs = [x for contour in self.outline(code) for x, _y, _on in contour]
                left = min([0, *xs])
                right = max([self.advance_units(code), *xs])
                if right - left > upem:
                    self.fit[code] = Fraction(upem) / Fraction(right - left)

    def check_snap_bands(self, ppem: int) -> None:
        """Refuse a ppem at which the band above the x-height would reach the cap height."""
        if not self.snap_overshoot:
            return
        for font in (self.font, self.fallback):
            if font is None or id(font) not in self.snap_zones:
                continue
            _base, x_height, cap = self.snap_zones[id(font)]
            if (cap - x_height) * ppem * SUPERSAMPLE <= self.snap_overshoot * font.units_per_em:
                raise _refuse(
                    "snap-overshoot-zones-overlap",
                    f"at ppem {ppem} a band of {self.snap_overshoot}/8 px above the x-height {x_height} "
                    f"reaches the cap height {cap} (units per em {font.units_per_em})",
                )

    def font_for(self, code: int) -> _Ttf:
        """The font that draws ``code``: the fallback only where the primary font has no glyph."""
        if code in self._fallback_set:
            assert self.fallback is not None
            return self.fallback
        return self.font

    def _scale(self, code: int) -> Fraction:
        """The code's horizontal factor: ``--scale-x`` and any ``--fit-em`` narrowing."""
        scale = self.scale_x
        fit = self.fit.get(code)
        if fit is not None:
            scale *= fit
        factor = self.width_factor.get(code)
        return scale if factor is None else scale * factor

    def set_width_factor(self, code: int, factor: Fraction) -> None:
        """Draw ``code`` at ``factor`` times its other horizontal scale and drop its cached rasters."""
        if factor == 1:
            self.width_factor.pop(code, None)
        else:
            self.width_factor[code] = factor
        for per_size in self._rasters.values():
            per_size.pop(code, None)

    def advance_units(self, code: int) -> int | Fraction:
        units = self.font_for(code).advance_units(self.gids[code])
        scale = self._scale(code)
        return units if scale == 1 else units * scale

    def _ellipsis_shift(self) -> int:
        """Font units that set the ellipsis on the full stop's line.

        A Japanese font centres U+2026 on the em, which reads as three raised dots in Latin text.
        """
        stop = self.font.glyph_id(FULL_STOP_CODE)
        if ELLIPSIS_CODE not in self.gids or stop is None or ELLIPSIS_CODE in self._fallback_set:
            raise _refuse("baseline-ellipsis-unavailable", "the code set or the font lacks U+2026 or U+002E")
        ellipsis_low = min((y for contour in self.font.outline(self.gids[ELLIPSIS_CODE]) for _x, y, _on in contour),
                           default=None)
        stop_low = min((y for contour in self.font.outline(stop) for _x, y, _on in contour), default=None)
        if ellipsis_low is None or stop_low is None:
            raise _refuse("baseline-ellipsis-unavailable", "U+2026 or U+002E has no outline")
        return int(stop_low) - int(ellipsis_low)

    def outline(self, code: int) -> list[list[tuple]]:
        """The code's contours in font units, after any shift this conversion asked for."""
        font = self.font_for(code)
        contours = font.outline(self.gids[code])
        shift = self.outline_shift.get(code, 0)
        scale = self._scale(code)
        if not shift and scale == 1:
            return contours
        if scale == 1:
            return [[(x, y + shift, on) for x, y, on in contour] for contour in contours]
        return [[(x * scale, y + shift, on) for x, y, on in contour] for contour in contours]

    def set_shift_x(self, code: int, shift_26_6: int) -> None:
        """Move ``code``'s outline right by ``shift_26_6`` and drop any raster planned before the move.

        A ppem search (``--metric-targets``) rasterizes every code before the shift is known, so a
        raster cached then would otherwise be served unshifted at the chosen ppem.
        """
        self.shift_x_26_6[code] = shift_26_6
        for per_size in self._rasters.values():
            per_size.pop(code, None)

    def raster_at(self, code: int, ppem: int) -> _Raster:
        per_size = self._rasters.setdefault(ppem, {})
        cached = per_size.get(code)
        if cached is None:
            contours = self.outline(code)
            font = self.font_for(code)
            upem = font.units_per_em
            if self.snap_overshoot:
                contours = _snap_overshoot(contours, self.snap_zones[id(font)], self.snap_overshoot, ppem, upem)
            shift = self.shift_x_26_6.get(code, 0)
            if shift:
                # A 26.6 shift is exact in font units as a rational: x26 = x * ppem * 64 / upem.
                offset = Fraction(shift * upem, ppem * 64)
                contours = [[(x + offset, y, on) for x, y, on in contour] for contour in contours]
            cached = _plan_raster(contours, ppem, upem)
            per_size[code] = cached
        return cached

    def extents_at(self, ppem: int, embolden_y: int = 0) -> tuple[int, int]:
        """Header ascender/descender in 26.6 as ``build_pgf`` would derive them.

        Mirrors ``pgf_writer._extrema``: every glyph contributes
        ``y_base = top*64`` and ``y_base - height*64``; zero-area glyphs
        contribute ``(0, 0)``.
        """
        ascender = 0
        descender = 0
        grow_top = -(-embolden_y // SUPERSAMPLE)
        for code in self.codes:
            raster = self.raster_at(code, ppem)
            if raster.width <= 0 or raster.height <= 0:
                continue
            top = raster.top + grow_top
            ascender = max(ascender, top * 64)
            descender = min(descender, raster.bottom * 64)
        return ascender, descender

    def extents_cheap(self, ppem: int) -> tuple[int, int]:
        """Predicted extents from scaled control points (an upper bound box)."""
        ascender = 0
        descender = 0
        for code in self.codes:
            contours = self.outline(code)
            if not contours:
                continue
            top = 0
            bottom = 0
            seen = False
            upem = self.font_for(code).units_per_em
            for contour in contours:
                for _x, y, _on in contour:
                    y26 = _to26_6(y, ppem, upem)
                    if not seen or y26 > top:
                        top = y26
                    if not seen or y26 < bottom:
                        bottom = y26
                    seen = True
            if not seen:
                continue
            ascender = max(ascender, -(-top // 64) * 64)
            descender = min(descender, (bottom // 64) * 64)
        return ascender, descender

    def search_ppem(self, targets: _MetricTargets, embolden_y: int = 0) -> tuple[int, tuple[int, int]]:
        """Smallest ppem whose exact header extrema meet both targets.

        The cheap control-point bound prunes candidate sizes; only candidates
        within tolerance plus two pixels are measured exactly, so the search
        stays fast while the acceptance decision uses the same extents the
        writer will emit.
        """
        grow_top = -(-embolden_y // SUPERSAMPLE)
        for ppem in range(targets.ppem_min, targets.ppem_max + 1):
            predicted_asc, predicted_desc = self.extents_cheap(ppem)
            slack = targets.tolerance_px + 2.0 + grow_top
            if abs(predicted_asc / 64 - targets.ascender_px) > slack:
                continue
            if abs(predicted_desc / 64 - targets.descender_px) > slack:
                continue
            ascender, descender = self.extents_at(ppem, embolden_y=embolden_y)
            if (
                abs(ascender / 64 - targets.ascender_px) <= targets.tolerance_px
                and abs(descender / 64 - targets.descender_px) <= targets.tolerance_px
            ):
                return ppem, (ascender, descender)
        raise _refuse(
            "metric-target-unreachable",
            f"no ppem in {targets.ppem_min}..{targets.ppem_max} lands the header within "
            f"{targets.tolerance_px}px of ascender {targets.ascender_px}px / "
            f"descender {targets.descender_px}px for this font",
        )


_GlyphImage = tuple[int, int, int, int, tuple[int, ...]]


def _glyph_image(planner: _Planner, code: int, ppem: int, embolden_x: int, embolden_y: int) -> _GlyphImage | None:
    """The code's trimmed image ``(left, top, width, height, samples)``, or None when it has no ink."""
    raster = planner.raster_at(code, ppem)
    grow_right = -(-embolden_x // SUPERSAMPLE)
    grow_top = -(-embolden_y // SUPERSAMPLE)
    if raster.width > 0 and raster.height > 0 and (grow_right or grow_top):
        raster = _Raster(
            edges=raster.edges,
            left=raster.left,
            bottom=raster.bottom,
            right=raster.right + grow_right,
            top=raster.top + grow_top,
        )
    if raster.width > pgf_writer.MAX_EDGE or raster.height > pgf_writer.MAX_EDGE:
        raise _refuse(
            "glyph-too-large",
            f"U+{code:04X} rasterizes to {raster.width}x{raster.height} at ppem {ppem}; "
            f"the record field holds at most {pgf_writer.MAX_EDGE}",
        )
    if raster.width <= 0 or raster.height <= 0:
        return None
    width, height, samples = _rasterize(raster, embolden_x, embolden_y)
    trimmed = _trim_to_ink(raster.left, raster.top, width, height, samples)
    return None if trimmed[2] <= 0 or trimmed[3] <= 0 else trimmed


def _half_coverage_rows(image: _GlyphImage | None) -> tuple[int, int] | None:
    """Top and bottom edges, in pixels above the baseline, of the rows whose peak reaches half coverage."""
    if image is None:
        return None
    _left, top, width, height, samples = image
    rows = [row for row in range(height) if max(samples[row * width:(row + 1) * width]) >= 8]
    return None if not rows else (top - rows[0], top - rows[-1] - 1)


#: How many pixels below, then above, a measured width rule 18 tries, nearest first, when no factor
#: that keeps the glyph's rows draws the measured width itself.
WIDTH_FALLBACK_STEPS = 3


def _pad_columns(image: _GlyphImage, width: int) -> _GlyphImage:
    """Rule 18: widen an image to ``width`` with blank columns, half on each side (the extra one on the right)."""
    left, top, old_width, height, samples = image
    before = (width - old_width) // 2
    after = width - old_width - before
    rows = [
        (0,) * before + samples[row * old_width:(row + 1) * old_width] + (0,) * after for row in range(height)
    ]
    return left - before, top, width, height, tuple(sample for row in rows for sample in row)


def _meet_width(
    planner: _Planner, code: int, ppem: int, embolden_x: int, embolden_y: int, target: int, image: _GlyphImage,
) -> _GlyphImage:
    """Rule 18: redraw ``code`` narrower or wider so its trimmed image is ``target`` pixels wide.

    The factor is k/1000 of the code's other horizontal scale, k in WIDTH_FACTOR_MIN..WIDTH_FACTOR_MAX,
    and it must keep the rows the glyph's ink reaches at half coverage (a horizontal scale must not
    move an x-height or cap-height row). The image width grows with k, so a binary search finds the
    factors that draw a given width. Of those that draw ``target`` and keep the rows, the one nearest
    1000 wins. When none does, the nearest narrower width some row-keeping factor draws, at most
    WIDTH_FALLBACK_STEPS pixels less, is taken and the caller pads it with blank columns
    (:func:`_pad_columns`); failing that the nearest wider one, at most as many pixels more;
    otherwise 1000. The outline is the font's own in every case; only its horizontal scale moves.
    """
    images: dict[int, _GlyphImage | None] = {1000: image}
    rows = _half_coverage_rows(image)

    def image_at(k: int) -> _GlyphImage | None:
        if k not in images:
            planner.set_width_factor(code, Fraction(k, 1000))
            images[k] = _glyph_image(planner, code, ppem, embolden_x, embolden_y)
        return images[k]

    def width_at(k: int) -> int:
        found = image_at(k)
        return 0 if found is None else found[2]

    def first_at_least(width: int) -> int:
        """The smallest k whose width is at least ``width``, or WIDTH_FACTOR_MAX + 1."""
        low, high = WIDTH_FACTOR_MIN, WIDTH_FACTOR_MAX + 1
        while low < high:
            middle = (low + high) // 2
            if width_at(middle) >= width:
                high = middle
            else:
                low = middle + 1
        return low

    def best_for(width: int) -> int | None:
        """The row-keeping factor nearest 1000 that draws ``width``, or None."""
        if width <= 0:
            return None
        first, last = first_at_least(width), first_at_least(width + 1) - 1
        for k in sorted(range(first, last + 1), key=lambda k: (abs(k - 1000), k)):
            if width_at(k) == width and _half_coverage_rows(image_at(k)) == rows:
                return k
        return None

    # The measured width; else the nearest narrower one (padded to the width after), else wider.
    widths = [target, *(target - step for step in range(1, WIDTH_FALLBACK_STEPS + 1)),
              *(target + step for step in range(1, WIDTH_FALLBACK_STEPS + 1))]
    chosen = next((k for k in map(best_for, widths) if k is not None), 1000)
    planner.set_width_factor(code, Fraction(chosen, 1000))
    found_image = image_at(chosen)
    return image if found_image is None else found_image


def _stroke_runs(pixels: tuple[int, ...], width: int) -> list[tuple[int, list[tuple[int, int]]]]:
    """Runs at half coverage in each row and which runs touch across rows (including diagonals)."""
    result = []
    previous: list[tuple[int, int]] = []
    for pos in range(0, len(pixels), width):
        spans: list[tuple[int, int]] = []
        for x, sample in enumerate(pixels[pos:pos + width]):
            if sample >= 8:
                if spans and spans[-1][1] == x - 1:
                    spans[-1] = (spans[-1][0], x)
                else:
                    spans.append((x, x))
        joins = [(i, j) for i, (a, b) in enumerate(previous) for j, (c, d) in enumerate(spans)
                 if a <= d + 1 and c <= b + 1]
        result.append((len(spans), joins))
        previous = spans
    return result


def _balance_edges(
    planner: _Planner, code: int, ppem: int, embolden_x: int, embolden_y: int, image: _GlyphImage,
    strengths: dict[str, int],
) -> _GlyphImage:
    """Try to leave a light edge between abutting measured boxes without thinning the letter."""
    left, top, width, height, samples = image
    if width < 4 or max(samples[::width]) >= 8 or max(samples[width - 1::width]) < 8:
        return image

    original = int(planner.width_factor.get(code, 1) * 1000)
    ink = sum(samples)
    # Share probe rasters between the two passes for this glyph only.
    cache: dict[tuple[int, int], _GlyphImage | None] = {}

    def at(factor: int, strength: int) -> _GlyphImage | None:
        if (factor, strength) not in cache:
            planner.set_width_factor(code, Fraction(factor, 1000))
            cache[factor, strength] = _glyph_image(planner, code, ppem, strength, embolden_y)
        return cache[factor, strength]

    # Try a faint trailing edge first, then a half-coverage limit with less
    # emboldening. The least change in ink wins, with ties going to the lighter stroke.
    for threshold, allowance in ((4, 3), (8, 2)):
        best = image
        best_factor, best_strength = original, embolden_x
        error = ink
        for strength in range(embolden_x, min(embolden_x + allowance, MAX_EMBOLDEN) + 1):
            # Search below the rule 18 factor for the transition from a light
            # edge to a dark or wider one. Check the actual raster at the boundary.
            low, high = WIDTH_FACTOR_MIN, original
            while low < high:
                mid = (low + high) // 2
                probe = at(mid, strength)
                if probe is None or probe[2] < width or (
                    probe[2] == width and max(probe[4][width - 1::width]) < threshold
                ):
                    low = mid + 1
                else:
                    high = mid
            if low == WIDTH_FACTOR_MIN:
                continue
            candidate = at(low - 1, strength)
            if candidate is None or candidate[:4] != (left, top, width, height):
                continue
            pixels = candidate[4]
            delta = abs(sum(pixels) - ink)
            if (delta < error and delta * 50 <= ink and max(pixels[::width]) < 8
                    and max(pixels[width - 1::width]) < threshold):
                best, error = candidate, delta
                best_factor, best_strength = low - 1, strength
        if best is not image and _stroke_runs(best[4], width) == _stroke_runs(samples, width):
            planner.set_width_factor(code, Fraction(best_factor, 1000))
            strengths[f"U+{code:04X}"] = best_strength
            return best
    planner.set_width_factor(code, Fraction(original, 1000))
    return image


def convert(
    data: bytes,
    *,
    input_path: str,
    output_path: str,
    codes: tuple[int, int] | None = None,
    code_points: CodePointSet | None = None,
    ppem: int | None = None,
    metric_targets: _MetricTargets | None = None,
    font_name: str = DEFAULT_FONT_NAME,
    font_type: str = DEFAULT_FONT_TYPE,
    pin: SourcePin | None = None,
    embolden_x: int = 0,
    embolden_y: int = 0,
    embolden_advance: int = 0,
    nominal_size_26_6: int | None = None,
    resolution_26_6: int = pgf_writer.DEFAULT_RESOLUTION,
    header_ascender_26_6: int | None = None,
    header_descender_26_6: int | None = None,
    baseline_ellipsis: bool = False,
    tracking: int = 0,
    digit_advance_26_6: int | None = None,
    fallback_data: bytes | None = None,
    fallback_path: str | None = None,
    fallback_pin: SourcePin | None = None,
    snap_overshoot: int = 0,
    scale_x: int = SCALE_X_NEUTRAL,
    vertical_advance: int | None = None,
    vertical_origin: int | None = None,
    fit_em: bool = False,
    horizontal_metrics: HorizontalMetrics | None = None,
    balance_edges: bool = False,
) -> Conversion:
    """Convert one pinned TrueType font into a PGF image plus its manifest.

    The code points come either from an inclusive ``codes`` range or from an explicit
    ``code_points`` set (a sparse set is written as a sparse character map). ``tracking`` adds that
    many sub-samples (eighths of a pixel, negative for tighter) to every advance.
    ``digit_advance_26_6`` gives the digits 0-9 one advance (tabular figures) and centres each
    digit's outline in the change. ``fallback_data`` is a second pinned font that draws only the
    code points the first lacks. ``snap_overshoot`` sets round letters' overshoots of less than that
    many sub-samples on the flat baseline, x-height and cap height (spec section 3, rule 13).
    ``scale_x`` widens (over 1000) or narrows outlines and advances by that many thousandths
    (rule 14). ``vertical_advance`` and ``vertical_origin`` set the vertical metrics (rule 16), in
    thousandths of the em the header declares. ``fit_em`` narrows each glyph wider than the em to
    the em (rule 17). ``horizontal_metrics`` gives the codes it lists their measured advance, image
    width and left, drawing each with its own outline (rule 18). For small regular Latin boxes
    that nearly abut, ``balance_edges`` tries a lighter trailing edge (rule 19). Every stage
    validates before the next runs; the returned bytes are final. Raises
    :class:`TtfConvertError` naming the refusal on any malformed, unsupported, or
    policy-violating input.
    """
    if codes is not None and code_points is not None:
        raise _refuse("conflicting-parameters", "--codes and --codepoints are mutually exclusive")
    if code_points is not None:
        code_list = list(code_points.codes)
        if not code_list:
            raise _refuse("empty-codepoint-set", "the code-point set lists no code points")
    else:
        first, last = codes if codes is not None else parse_code_range(DEFAULT_CODES)
        if first > last:
            raise _refuse("bad-code-range", f"U+{first:04X}..U+{last:04X} starts after it ends")
        code_list = list(range(first, last + 1))
    first, last = code_list[0], code_list[-1]
    if metric_targets is not None and ppem is not None:
        raise _refuse("conflicting-parameters", "--ppem and --metric-targets are mutually exclusive")
    if ppem is None and metric_targets is None:
        ppem = DEFAULT_PPEM
    if ppem is not None and not MIN_PPEM <= ppem <= MAX_PPEM:
        raise _refuse("ppem-out-of-range", f"ppem {ppem} is outside {MIN_PPEM}..{MAX_PPEM}")
    for label, strength in (
        ("--embolden-x", embolden_x),
        ("--embolden-y", embolden_y),
        ("--embolden-advance", embolden_advance),
    ):
        if isinstance(strength, bool) or not isinstance(strength, int) or not 0 <= strength <= MAX_EMBOLDEN:
            raise _refuse(
                "embolden-out-of-range",
                f"{label} {strength!r} is outside 0..{MAX_EMBOLDEN} sub-samples",
            )

    if isinstance(tracking, bool) or not isinstance(tracking, int) or not MIN_TRACKING <= tracking <= MAX_TRACKING:
        raise _refuse(
            "tracking-out-of-range",
            f"--tracking {tracking!r} is outside {MIN_TRACKING}..{MAX_TRACKING} sub-samples",
        )
    if digit_advance_26_6 is not None and (
        isinstance(digit_advance_26_6, bool) or not isinstance(digit_advance_26_6, int)
        or not 64 <= digit_advance_26_6 <= pgf_writer.MAX_EDGE * 64
    ):
        raise _refuse(
            "digit-advance-out-of-range",
            f"--digit-advance {digit_advance_26_6!r} is outside 64..{pgf_writer.MAX_EDGE * 64} (26.6 px)",
        )
    if (
        isinstance(snap_overshoot, bool) or not isinstance(snap_overshoot, int)
        or not 0 <= snap_overshoot <= MAX_SNAP_OVERSHOOT
    ):
        raise _refuse(
            "snap-overshoot-out-of-range",
            f"--snap-overshoot {snap_overshoot!r} is outside 0..{MAX_SNAP_OVERSHOOT} sub-samples",
        )
    if isinstance(scale_x, bool) or not isinstance(scale_x, int) or not MIN_SCALE_X <= scale_x <= MAX_SCALE_X:
        raise _refuse(
            "scale-x-out-of-range",
            f"--scale-x {scale_x!r} is outside {MIN_SCALE_X}..{MAX_SCALE_X} thousandths",
        )
    for label, value in (("--vertical-advance", vertical_advance), ("--vertical-origin", vertical_origin)):
        if value is not None and (
            isinstance(value, bool) or not isinstance(value, int) or not MIN_VERTICAL <= value <= MAX_VERTICAL
        ):
            raise _refuse(
                "vertical-metric-out-of-range",
                f"{label} {value!r} is outside {MIN_VERTICAL}..{MAX_VERTICAL} thousandths of the em",
            )
    if not isinstance(balance_edges, bool) or (
        balance_edges and (horizontal_metrics is None or horizontal_metrics.slot != "ltn8" or font_type != "Regular")
    ):
        raise _refuse("conflicting-parameters", "--balance-edges requires Regular style and the ltn8 metrics slot")
    if not isinstance(fit_em, bool):
        raise _refuse("conflicting-parameters", f"fit_em must be a boolean, not {fit_em!r}")
    if (fallback_data is None) != (fallback_path is None):
        raise _refuse("conflicting-parameters", "a fallback font needs both its bytes and its path")
    if fallback_pin is not None and fallback_data is None:
        raise _refuse("conflicting-parameters", "--fallback-pin needs --fallback")
    if fallback_data is not None and (pin is None) != (fallback_pin is None):
        raise _refuse("conflicting-parameters", "pin both fonts or neither: --pin and --fallback-pin go together")

    validate_output_name(font_name, pin)
    validate_output_name(font_type, pin)
    if fallback_pin is not None:
        validate_output_name(font_name, fallback_pin)
        validate_output_name(font_type, fallback_pin)

    font = _Ttf(data)
    fallback = _Ttf(fallback_data) if fallback_data is not None else None
    planner = _Planner(
        font, code_list, baseline_ellipsis=baseline_ellipsis, fallback=fallback, snap_overshoot=snap_overshoot,
        scale_x=scale_x, fit_em=fit_em,
    )
    if fallback is not None and not planner.fallback_codes:
        raise _refuse("fallback-unused", "the first font draws every code point; drop --fallback")

    chosen_targets: dict | None = None
    if metric_targets is not None:
        ppem, extents = planner.search_ppem(metric_targets, embolden_y=embolden_y)
        chosen_targets = {
            "ascender_px": metric_targets.ascender_px,
            "descender_px": metric_targets.descender_px,
            "tolerance_px": metric_targets.tolerance_px,
            "ppem_min": metric_targets.ppem_min,
            "ppem_max": metric_targets.ppem_max,
            "achieved_ascender_26_6": extents[0],
            "achieved_descender_26_6": extents[1],
        }
    assert ppem is not None
    planner.check_snap_bands(ppem)

    if digit_advance_26_6 is not None:
        if any(code not in planner.gids for code in DIGIT_CODES):
            raise _refuse("digit-advance-unavailable", "--digit-advance needs the digits 0-9 in the code set")
        for code in DIGIT_CODES:
            if horizontal_metrics is not None and code in horizontal_metrics.values:
                continue  # rule 18 sets this digit's advance and place
            natural = _to26_6(planner.advance_units(code), ppem, planner.font_for(code).units_per_em)
            # Half the change on each side, rounded down to whole 26.6 units: deterministic and exact.
            planner.set_shift_x(code, (digit_advance_26_6 - natural) // 2)

    glyphs: list[pgf_writer.Glyph] = []
    zero_area: list[int] = []
    max_width = max_height = 0
    # A table may list characters this code set leaves out; only the codes converted take its values.
    measured = {} if horizontal_metrics is None else {
        code: values for code, values in horizontal_metrics.values.items() if code in planner.gids
    }
    edge_strengths: dict[str, int] = {}
    inexact: list[int] = []
    padded: list[int] = []
    for code in planner.codes:
        glyph_image = _glyph_image(planner, code, ppem, embolden_x, embolden_y)
        target = measured.get(code)
        if target is not None:
            advance_x = target[0]
            if glyph_image is not None and target[1] > 0:
                glyph_image = _meet_width(planner, code, ppem, embolden_x, embolden_y, target[1], glyph_image)
                if glyph_image[2] < target[1]:
                    glyph_image = _pad_columns(glyph_image, target[1])
                    padded.append(code)
                elif glyph_image[2] > target[1]:
                    inexact.append(code)
                elif balance_edges and target[2] == 0 and abs(advance_x - target[1] * 64) < 64:
                    glyph_image = _balance_edges(
                        planner, code, ppem, embolden_x, embolden_y, glyph_image, edge_strengths,
                    )
                glyph_image = (target[2], *glyph_image[1:])
        else:
            if digit_advance_26_6 is not None and code in DIGIT_CODES:
                advance_x = digit_advance_26_6
            else:
                advance_x = _to26_6(planner.advance_units(code), ppem, planner.font_for(code).units_per_em)
            advance_x += (embolden_advance + tracking) * SUB_PIXEL
        if glyph_image is None:
            zero_area.append(code)
            glyphs.append(pgf_writer.Glyph(code=code, width=0, height=0, samples=(), advance_x=advance_x))
            continue
        left, top, width, height, samples = glyph_image
        max_width = max(max_width, width)
        max_height = max(max_height, height)
        glyphs.append(
            pgf_writer.Glyph(
                code=code,
                width=width,
                height=height,
                samples=samples,
                adjust_x=left,
                adjust_y=top,
                advance_x=advance_x,
                dimension_width=width * pgf_writer.POINTS,
                dimension_height=height * pgf_writer.POINTS,
                x_left=left * pgf_writer.POINTS,
                y_base=top * pgf_writer.POINTS,
            )
        )

    nominal_em_26_6 = ppem * 64 if nominal_size_26_6 is None else nominal_size_26_6
    glyphs = _vertical_metrics(
        glyphs,
        nominal_em_26_6=nominal_em_26_6,
        resolution_26_6=resolution_26_6,
        header_extents=(header_ascender_26_6, header_descender_26_6),
        vertical_advance=VERTICAL_ADVANCE_DEFAULT if vertical_advance is None else vertical_advance,
        vertical_origin=vertical_origin,
    )

    try:
        image = pgf_writer.build_pgf(
            glyphs,
            font_name=font_name,
            font_type=font_type,
            nominal_em_26_6=nominal_em_26_6,
            resolution_26_6=resolution_26_6,
            ascender_26_6=header_ascender_26_6,
            descender_26_6=header_descender_26_6,
        )
    except pgf_writer.PgfWriteError as exc:
        prefix = f"{exc.reason}: "
        detail = str(exc)[len(prefix) :] if str(exc).startswith(prefix) else str(exc)
        raise TtfConvertError(exc.reason, detail) from exc

    manifest = _build_manifest(
        data=data,
        image=image,
        font=font,
        planner=planner,
        codes=(first, last),
        code_points=code_points,
        ppem=ppem,
        glyphs=glyphs,
        zero_area=zero_area,
        max_width=max_width,
        max_height=max_height,
        font_name=font_name,
        font_type=font_type,
        input_path=input_path,
        output_path=output_path,
        pin=pin,
        metric_targets=chosen_targets,
        embolden=(embolden_x, embolden_y, embolden_advance),
        nominal_size_26_6=ppem * 64 if nominal_size_26_6 is None else nominal_size_26_6,
        resolution_26_6=resolution_26_6,
        header_extents=(header_ascender_26_6, header_descender_26_6),
        baseline_ellipsis=baseline_ellipsis,
        tracking=tracking,
        digit_advance_26_6=digit_advance_26_6,
        snap_overshoot=snap_overshoot,
        scale_x=scale_x,
        vertical=(vertical_advance, vertical_origin),
        fit_em=fit_em,
        horizontal_metrics=None if horizontal_metrics is None else {
            "edge_strengths": edge_strengths if balance_edges else None,
            "table": horizontal_metrics, "applied": len(measured), "inexact": inexact, "padded": padded,
        },
        fallback=None if fallback is None else {
            "data": fallback_data, "font": fallback, "path": fallback_path, "pin": fallback_pin,
            "codes": planner.fallback_codes,
        },
    )
    return Conversion(
        image=image,
        glyphs=tuple(glyphs),
        manifest=manifest,
        ppem=ppem,
        codes=(first, last),
    )


def _em_fraction_26_6(nominal_em_26_6: int, resolution_26_6: int, thousandths: int) -> int:
    """``thousandths`` of the em the header declares, in 26.6 px, rounded half up.

    The em is the nominal size (26.6 points) at the resolution (26.6 dpi): ``size * dpi / 72`` px,
    so ``nominal * resolution / (72 * 64)`` in 26.6 px; 10.125 points at 128 dpi is 1152 (18 px).
    """
    numerator = nominal_em_26_6 * resolution_26_6 * thousandths
    denominator = 72 * 64 * 1000
    return (2 * numerator + denominator) // (2 * denominator)


def _vertical_metrics(
    glyphs: list[pgf_writer.Glyph],
    *,
    nominal_em_26_6: int,
    resolution_26_6: int,
    header_extents: tuple[int | None, int | None],
    vertical_advance: int,
    vertical_origin: int | None,
) -> list[pgf_writer.Glyph]:
    """Rule 16: set each glyph's vertical bearings and advance as the console fonts do.

    Bearing X centres the box on the vertical origin: minus half its 26.6 width, rounded down.
    The advance is ``vertical_advance`` thousandths of the em. Bearing Y is, with
    ``vertical_origin``, the distance from that many thousandths of the em above the baseline down
    to the glyph's top; without it, half the room the advance leaves beyond the header's
    ascender-to-descender height, the same for every glyph.
    """
    advance_y = _em_fraction_26_6(nominal_em_26_6, resolution_26_6, vertical_advance)
    origin = margin = 0
    if vertical_origin is not None:
        origin = _em_fraction_26_6(nominal_em_26_6, resolution_26_6, vertical_origin)
    else:
        # The header's extents: as given, else the glyphs' extremes as the writer derives them.
        ascender, descender = header_extents
        if ascender is None:
            ascender = max(glyph.y_base or 0 for glyph in glyphs)
        if descender is None:
            descender = min((glyph.y_base or 0) - glyph.height * pgf_writer.POINTS for glyph in glyphs)
        margin = (advance_y - (ascender - descender)) // 2
    out = []
    for glyph in glyphs:
        y_base = glyph.y_base or 0
        out.append(
            replace(
                glyph,
                advance_y=advance_y,
                x_center=-(glyph.width * pgf_writer.POINTS // 2),
                y_top=origin - y_base if vertical_origin is not None else margin,
            )
        )
    return out


def _read_header_fields(image: bytes) -> dict:
    """Read back the identity and extrema the writer actually emitted."""
    return {
        "revision": struct.unpack_from("<i", image, 0x08)[0],
        "first_glyph": struct.unpack_from("<H", image, 0xB6)[0],
        "last_glyph": struct.unpack_from("<H", image, 0xB8)[0],
        "horizontal_size_26_6": struct.unpack_from("<i", image, 0x24)[0],
        "vertical_size_26_6": struct.unpack_from("<i", image, 0x28)[0],
        "ascender_26_6": struct.unpack_from("<i", image, 0xD4)[0],
        "descender_26_6": struct.unpack_from("<i", image, 0xD8)[0],
        "max_width_26_6": struct.unpack_from("<i", image, 0xF4)[0],
        "max_height_26_6": struct.unpack_from("<i", image, 0xF8)[0],
        "max_advance_26_6": struct.unpack_from("<i", image, 0xEC)[0],
    }


def _build_manifest(
    *,
    data: bytes,
    image: bytes,
    font: _Ttf,
    planner: _Planner,
    codes: tuple[int, int],
    code_points: CodePointSet | None,
    ppem: int,
    glyphs: list[pgf_writer.Glyph],
    zero_area: list[int],
    max_width: int,
    max_height: int,
    font_name: str,
    font_type: str,
    input_path: str,
    output_path: str,
    pin: SourcePin | None,
    metric_targets: dict | None,
    nominal_size_26_6: int,
    resolution_26_6: int,
    embolden: tuple[int, int, int] = (0, 0, 0),
    header_extents: tuple[int | None, int | None] = (None, None),
    baseline_ellipsis: bool = False,
    tracking: int = 0,
    digit_advance_26_6: int | None = None,
    snap_overshoot: int = 0,
    scale_x: int = SCALE_X_NEUTRAL,
    vertical: tuple[int | None, int | None] = (None, None),
    fit_em: bool = False,
    horizontal_metrics: dict | None = None,
    fallback: dict | None = None,
) -> dict:
    first, last = codes
    header = _read_header_fields(image)
    license_block = _license_block(pin)
    parameters: dict[str, object] = {
        "ppem": ppem,
        "nominal_em_26_6": nominal_size_26_6,
        "resolution_26_6": resolution_26_6,
        "header_ascender_26_6": header_extents[0],
        "header_descender_26_6": header_extents[1],
        "baseline_ellipsis": baseline_ellipsis,
        "supersample": SUPERSAMPLE,
        "coverage_bits": 4,
        "rounding": "scale: floor(x * ppem * 64 / upem + 1/2); coverage: floor((n * 15 + 32) / 64)",
        "hinting": "none",
        "advance_rounding": "26.6, half-up from font units",
        "embolden": {
            "unit": "sub-sample (1/8 pixel)",
            "x": embolden[0],
            "y": embolden[1],
            "advance": embolden[2],
        },
    }
    # Keys added in converter 0.4.0 appear only when used, so a conversion that uses none of them
    # has the keys it had before.
    if tracking:
        parameters["tracking_sub_samples"] = tracking
    if digit_advance_26_6 is not None:
        parameters["digit_advance_26_6"] = digit_advance_26_6
    # Added in converter 0.5.0, likewise only when used.
    if snap_overshoot:
        snap: dict[str, object] = {
            "unit": "sub-sample (1/8 pixel)",
            "threshold": snap_overshoot,
            "zones": _zones_record(planner.snap_zones[id(font)]),
        }
        if planner.fallback is not None and id(planner.fallback) in planner.snap_zones:
            snap["fallback_zones"] = _zones_record(planner.snap_zones[id(planner.fallback)])
        parameters["snap_overshoot"] = snap
    # Added in converter 0.6.0, likewise only when used.
    if scale_x != SCALE_X_NEUTRAL:
        parameters["scale_x_thousandths"] = scale_x
    # Added in converter 0.8.0, likewise only when given.
    if vertical[0] is not None:
        parameters["vertical_advance_thousandths"] = vertical[0]
    if vertical[1] is not None:
        parameters["vertical_origin_thousandths"] = vertical[1]
    # Added in converter 0.9.0, likewise only when given: the codes narrowed to the em.
    if fit_em:
        parameters["fit_em"] = {"codes": sorted(planner.fit)}
    # Added in converter 0.10.0, likewise only when given: the measured table rule 18 applied.
    if horizontal_metrics is not None:
        table: HorizontalMetrics = horizontal_metrics["table"]
        metrics: dict[str, object] = {
            "path": table.file_name,
            "sha256": table.sha256,
            "slot": table.slot,
            "evidence": table.evidence,
            "fields": list(HORIZONTAL_METRICS_FIELDS),
            "codes": len(table.values),
            "codes_applied": horizontal_metrics["applied"],
            "width_padded_codes": horizontal_metrics["padded"],
            "width_not_met_codes": horizontal_metrics["inexact"],
            "width_factors": {
                f"U+{code:04X}": int(factor * 1000) for code, factor in sorted(planner.width_factor.items())
            },
        }
        if horizontal_metrics["edge_strengths"] is not None:
            metrics["balanced_embolden_x"] = horizontal_metrics["edge_strengths"]
        parameters["horizontal_metrics"] = metrics
    manifest = {
        "converter": {
            "name": CONVERTER_NAME,
            "version": CONVERTER_VERSION,
            "spec": SPEC_PATH,
        },
        "coverage": {
            "first": first,
            "last": last,
            "count": len(glyphs),
            "span": last - first + 1,
            "range": f"U+{first:04X}..U+{last:04X}",
        },
        "code_points": None
        if code_points is None
        else {
            "count": len(code_points.codes),
            "path": code_points.source,
            "sha256": code_points.sha256,
        },
        "glyphs": {
            "count": len(glyphs),
            "zero_area_codes": zero_area,
            "max_width_px": max_width,
            "max_height_px": max_height,
        },
        "input": {
            "path": _leaf_name(input_path),
            "sha256": hashlib.sha256(data).hexdigest(),
            "size_bytes": len(data),
            "units_per_em": font.units_per_em,
            "num_glyphs": font.num_glyphs,
            "outline_format": "glyf",
            "tables_used": list(REQUIRED_TABLES),
        },
        "license": license_block,
        "metric_targets": metric_targets,
        "output": {
            "path": _leaf_name(output_path),
            "sha256": hashlib.sha256(image).hexdigest(),
            "size_bytes": len(image),
            "font_name": font_name,
            "font_type": font_type,
            **header,
        },
        "parameters": parameters,
    }
    if fallback is not None:
        fallback_font = fallback["font"]
        manifest["fallback"] = {
            "input": {
                "path": _leaf_name(fallback["path"]),
                "sha256": hashlib.sha256(fallback["data"]).hexdigest(),
                "size_bytes": len(fallback["data"]),
                "units_per_em": fallback_font.units_per_em,
                "num_glyphs": fallback_font.num_glyphs,
                "outline_format": "glyf",
            },
            "license": _license_block(fallback["pin"]),
            "codes": list(fallback["codes"]),
        }
    return manifest


def _zones_record(zones: tuple[int | Fraction, int | Fraction, int | Fraction]) -> dict[str, object]:
    """Flat edges in font units for the manifest: an integer, or ``"p/q"`` for a scaled component."""
    def value(edge: int | Fraction) -> object:
        if isinstance(edge, Fraction) and edge.denominator != 1:
            return f"{edge.numerator}/{edge.denominator}"
        return int(edge)
    base, x_height, cap = zones
    return {"baseline": value(base), "x_height": value(x_height), "cap_height": value(cap)}


def _license_block(pin: SourcePin | None) -> dict | None:
    if pin is None:
        return None
    return {
        "spdx": pin.spdx,
        "copyright": pin.copyright,
        "reserved_font_names": list(pin.reserved_font_names),
        "license_text_file": pin.license_text_file,
        "license_text_sha256": pin.license_text_sha256,
        "license_text": pin.license_text,
        "source": dict(pin.source),
        "family": pin.family,
    }


def _leaf_name(path: str) -> str:
    """The final path component under either host separator.

    The manifest records file names only, so a build run from another directory, or on another
    host, writes the same bytes (plan 6.2).
    """
    return re.split(r"[\\/]", path)[-1]


def manifest_bytes(manifest: dict) -> bytes:
    """Canonical manifest JSON: sorted keys, 2-space indent, trailing newline."""
    return (json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=True) + "\n").encode("utf-8")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


#: Windows refuses to rename a file another program has open, and a virus scanner opens a new file
#: for a moment. Other systems do not, so nothing is retried there.
_RENAME_RETRY_DELAYS_S = (0.1, 0.25, 0.5, 1.0, 2.0) if os.name == "nt" else ()


def _write_file(path: Path, data: bytes) -> None:
    """Put ``data`` under ``path`` in one step: written and flushed under another name, then renamed."""
    staged = path.with_name(f"{path.name}.tmp.{os.getpid()}")
    try:
        with staged.open("wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        for delay in (*_RENAME_RETRY_DELAYS_S, None):
            try:
                os.replace(staged, path)
                return
            except PermissionError:
                if delay is None:
                    raise
                time.sleep(delay)
    finally:
        staged.unlink(missing_ok=True)


def _write_outputs(output: Path, image: bytes, companions: list[tuple[Path, bytes]]) -> None:
    """Write the font last, so that a font under its final name always has its companions (#5695).

    Make looks at the font only. An earlier font goes first: a run stopped in between must leave
    no font, because that one may be the incomplete one this run replaces.
    """
    output.unlink(missing_ok=True)
    for path, data in companions:
        _write_file(path, data)
    _write_file(output, image)


def _licence_text(licence: Path, fallback: Path | None, names: list[str] | None) -> bytes:
    """The licence file that ships beside the font: the font's own text unchanged, or, for a font
    drawn from two sources, both texts under their fonts' names (OFL section 2)."""
    if fallback is None or names is None:
        return licence.read_bytes()
    first, second = names
    return (f"{first}:\n\n{licence.read_text(encoding='utf-8')}\n\n"
            f"{second} (the characters {first} lacks):\n\n{fallback.read_text(encoding='utf-8')}").encode()


def _main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Convert a pinned TrueType-outline font into a deterministic PGF fixture (issue #313)."
    )
    parser.add_argument("output", type=Path, help="destination .pgf path")
    parser.add_argument("input", type=Path, help="source .ttf path")
    parser.add_argument("--pin", type=Path, help="font-pin/v1 JSON binding the input digest and licence")
    parser.add_argument("--manifest", type=Path, help="conversion manifest output (requires --pin)")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--codes", default=None, help="code or START-END range (default 0x20-0x7E)")
    source.add_argument(
        "--codepoints",
        type=Path,
        help="file listing code points, one per line, strictly ascending (sparse output)",
    )
    source.add_argument(
        "--jis-x-0208-japanese",
        action="store_true",
        help="use JIS X 0201 Roman/half-width katakana and JIS X 0208 rows 1-8/16-47 (sparse output)",
    )
    source.add_argument(
        "--latin-1-text",
        action="store_true",
        help="use Latin-1 text set (ASCII, Latin-1 Supplement, Latin Extended-A, common symbols; sparse output)",
    )
    source.add_argument(
        "--latin-cyrillic-text",
        action="store_true",
        help="use the Latin text set widened to the console Latin fonts' characters (Cyrillic, symbols; sparse)",
    )
    source.add_argument(
        "--japanese-text",
        action="store_true",
        help="use JIS X 0201, all of JIS X 0208 (both kanji levels), CP932 and Latin-1 (sparse output)",
    )
    source.add_argument(
        "--ks-x-1001-korean",
        action="store_true",
        help="use ASCII, KS X 1001 Korean text rows 1-4/6-9, and modern Hangul syllables (sparse output)",
    )
    size = parser.add_mutually_exclusive_group()
    size.add_argument("--ppem", type=int, help=f"pixel size of the em (default {DEFAULT_PPEM})")
    size.add_argument("--metric-targets", type=Path, help="metric-target policy JSON; selects the ppem")
    parser.add_argument("--font-name", default=DEFAULT_FONT_NAME, help="honest PGF fontName")
    parser.add_argument("--font-type", default=DEFAULT_FONT_TYPE, help="PGF fontType (style)")
    parser.add_argument(
        "--embolden-x",
        type=int,
        default=0,
        help=f"synthetic emboldening: widen strokes rightwards by N/8 px (0..{MAX_EMBOLDEN}, default 0)",
    )
    parser.add_argument(
        "--embolden-y",
        type=int,
        default=0,
        help=f"synthetic emboldening: thicken strokes upwards by N/8 px (0..{MAX_EMBOLDEN}, default 0)",
    )
    parser.add_argument(
        "--embolden-advance",
        type=int,
        default=0,
        help=f"add N/8 px to every advance to make room for bolder strokes (0..{MAX_EMBOLDEN}, default 0)",
    )
    parser.add_argument(
        "--tracking",
        type=int,
        default=0,
        help=f"add N/8 px to every advance ({MIN_TRACKING}..{MAX_TRACKING}, default 0)",
    )
    parser.add_argument(
        "--digit-advance",
        type=int,
        help="give the digits 0-9 this advance in 26.6 px, each centred in it (tabular figures)",
    )
    parser.add_argument(
        "--snap-overshoot",
        type=int,
        default=0,
        help="set overshoots of less than N/8 px on the flat baseline, x-height and cap height "
        f"measured from H and x (0..{MAX_SNAP_OVERSHOOT}, default 0: off)",
    )
    parser.add_argument(
        "--fit-em",
        action="store_true",
        help="narrow each glyph wider than the em (its advance or outline) to the em, as a "
        "full-width cell (spec section 3, rule 17)",
    )
    parser.add_argument(
        "--scale-x",
        type=int,
        default=SCALE_X_NEUTRAL,
        help=f"scale outlines and advances horizontally by N/1000 ({MIN_SCALE_X}..{MAX_SCALE_X}, "
        f"default {SCALE_X_NEUTRAL}: off)",
    )
    parser.add_argument(
        "--vertical-advance",
        type=int,
        help=f"vertical advance in thousandths of the header's em ({MIN_VERTICAL}..{MAX_VERTICAL}, "
        f"default {VERTICAL_ADVANCE_DEFAULT})",
    )
    parser.add_argument(
        "--vertical-origin",
        type=int,
        help="put each glyph's vertical bearing Y below this many thousandths of the em above the "
        f"baseline ({MIN_VERTICAL}..{MAX_VERTICAL}; default: the margin above the ascender)",
    )
    parser.add_argument(
        "--horizontal-metrics",
        type=Path,
        help=f"{HORIZONTAL_METRICS_SCHEMA} table: give each code it lists that advance, image width and "
        "left, keeping the font's own outline (spec section 3, rule 18); needs --horizontal-metrics-slot",
    )
    parser.add_argument(
        "--balance-edges", action="store_true",
        help="lighten trailing edges inside measured small regular Latin boxes (ltn8 only, spec section 3 rule 19)",
    )
    parser.add_argument("--horizontal-metrics-slot", help="the table's slot to apply (for example ltn0)")
    parser.add_argument("--fallback", type=Path, help="second .ttf drawing only the code points the input lacks")
    parser.add_argument("--fallback-pin", type=Path, help="font-pin/v1 JSON for --fallback")
    parser.add_argument("--licence", type=Path, help="licence text to put beside the font (needs --licence-output)")
    parser.add_argument("--licence-output", type=Path, help="where the licence text goes")
    parser.add_argument("--fallback-licence", type=Path, help="licence text of --fallback, for the same file")
    parser.add_argument(
        "--licence-names",
        nargs=2,
        metavar=("NAME", "FALLBACK_NAME"),
        help="the two fonts' names, which head their licence texts (with --fallback-licence)",
    )
    parser.add_argument(
        "--nominal-size",
        type=int,
        help="header horizontal and vertical size in 26.6 points (default: ppem * 64)",
    )
    parser.add_argument(
        "--resolution",
        type=int,
        default=pgf_writer.DEFAULT_RESOLUTION,
        help=f"header horizontal and vertical resolution in 26.6 dpi (default {pgf_writer.DEFAULT_RESOLUTION})",
    )
    parser.add_argument("--header-ascender", type=int, help="header ascender in 26.6 px (default: the glyphs' extreme)")
    parser.add_argument("--header-descender", type=int, help="header descender in 26.6 px (default: the glyphs' extreme)")
    parser.add_argument(
        "--baseline-ellipsis",
        action="store_true",
        help="set U+2026 on the line of U+002E, for a font that centres it on the em",
    )
    args = parser.parse_args(argv)

    if args.manifest is not None and args.pin is None:
        parser.error("--manifest requires --pin so the manifest can carry attribution and licence material")
    if (args.licence is None) != (args.licence_output is None):
        parser.error("--licence and --licence-output need each other")
    if (args.fallback_licence is None) != (args.licence_names is None):
        parser.error("--fallback-licence and --licence-names need each other")
    if args.fallback_licence is not None and args.licence is None:
        parser.error("--fallback-licence needs --licence")

    try:
        licence = None if args.licence is None else _licence_text(
            args.licence, args.fallback_licence, args.licence_names)
        data: bytes | None = None
        fallback_data: bytes | None = None

        def load_input_font() -> bytes:
            nonlocal data
            if data is None:
                data = _read_font_bytes(args.input)
            return data

        def load_fallback_font() -> bytes | None:
            nonlocal fallback_data
            if fallback_data is None and args.fallback is not None:
                fallback_data = _read_font_bytes(args.fallback)
            return fallback_data

        if args.codepoints is not None:
            code_points = load_code_points(args.codepoints)
        elif args.jis_x_0208_japanese:
            code_points = jis_x_0208_japanese_code_points()
        elif args.latin_1_text:
            code_points = latin_1_text_code_points()
        elif args.latin_cyrillic_text or args.japanese_text:
            faces = [_Ttf(load_input_font())]
            fb = load_fallback_font()
            if fb is not None:
                faces.append(_Ttf(fb))

            def draws(code: int) -> bool:
                return any(face.glyph_id(code) is not None for face in faces)

            code_points = (latin_cyrillic_text_code_points if args.latin_cyrillic_text else japanese_text_code_points)(
                draws
            )
        elif args.ks_x_1001_korean:
            code_points = ks_x_1001_korean_code_points()
        else:
            code_points = None
        codes = None if code_points is not None else parse_code_range(args.codes or DEFAULT_CODES)
        data = load_input_font()
        pin = load_pin(args.pin, data, args.input) if args.pin is not None else None
        fallback_data = load_fallback_font()
        fallback_pin = (
            load_pin(args.fallback_pin, fallback_data, args.fallback)
            if args.fallback_pin is not None and fallback_data is not None else None
        )
        if args.fallback_pin is not None and fallback_data is None:
            raise _refuse("conflicting-parameters", "--fallback-pin needs --fallback")
        targets = load_metric_targets(args.metric_targets) if args.metric_targets is not None else None
        if (args.horizontal_metrics is None) != (args.horizontal_metrics_slot is None):
            raise _refuse("conflicting-parameters", "--horizontal-metrics and --horizontal-metrics-slot go together")
        horizontal = (
            load_horizontal_metrics(args.horizontal_metrics, args.horizontal_metrics_slot)
            if args.horizontal_metrics is not None else None
        )
        conversion = convert(
            data,
            input_path=str(args.input),
            output_path=str(args.output),
            codes=codes,
            code_points=code_points,
            ppem=args.ppem,
            metric_targets=targets,
            font_name=args.font_name,
            font_type=args.font_type,
            pin=pin,
            embolden_x=args.embolden_x,
            embolden_y=args.embolden_y,
            embolden_advance=args.embolden_advance,
            nominal_size_26_6=args.nominal_size,
            resolution_26_6=args.resolution,
            header_ascender_26_6=args.header_ascender,
            header_descender_26_6=args.header_descender,
            baseline_ellipsis=args.baseline_ellipsis,
            tracking=args.tracking,
            digit_advance_26_6=args.digit_advance,
            fallback_data=fallback_data,
            fallback_path=None if args.fallback is None else str(args.fallback),
            fallback_pin=fallback_pin,
            snap_overshoot=args.snap_overshoot,
            scale_x=args.scale_x,
            vertical_advance=args.vertical_advance,
            vertical_origin=args.vertical_origin,
            fit_em=args.fit_em,
            horizontal_metrics=horizontal,
            balance_edges=args.balance_edges,
        )
        manifest = manifest_bytes(conversion.manifest)
    except TtfConvertError as exc:
        print(f"{CONVERTER_NAME}: refused: {exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"{CONVERTER_NAME}: unreadable input: {exc}", file=sys.stderr)
        return 2

    companions = [(args.manifest, manifest)] if args.manifest is not None else []
    if licence is not None:
        companions.append((args.licence_output, licence))
    try:
        _write_outputs(args.output, conversion.image, companions)
    except OSError as exc:
        for path in (args.output, *(path for path, _ in companions)):
            path.unlink(missing_ok=True)
        print(f"{CONVERTER_NAME}: cannot write output: {exc}", file=sys.stderr)
        return 1
    digest = hashlib.sha256(conversion.image).hexdigest()
    print(f"{args.output} {len(conversion.image)} bytes sha256={digest}")
    if args.manifest is not None:
        print(f"{args.manifest} {len(manifest)} bytes sha256={hashlib.sha256(manifest).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(_main(sys.argv[1:]))
