# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Host-side parsers for the PSP hardware golden streams.

Consolidated from the six per-probe modules ``parse_audio_query.py``,
``parse_cache_alias.py``, ``parse_ctrl_clock.py``, ``parse_fpu_vector.py``,
``parse_io_matrix.py`` and ``parse_phaseb.py``.  This is a relocation, not a
rewrite.  Every parser keeps its strict and non-strict semantics, its error
messages, its exception type, its field names, its field ordering and its
constants unchanged; each section below is the former module verbatim apart from
the per-probe constant prefixes described next.

The mailbox delete/wait parser is a new strict record contract for the
source-owned PSP kernel-object probe.  It validates stream completeness and
exact field sets without asserting any measured PSP return code.

Two constant names were defined by several of those modules with *different*
values, so each keeps its own value under a distinct per-probe name rather than
being merged: ``EXPECTED_TEST_ID`` and ``EXPECTED_TERMINAL_COUNT`` (audio, cache,
fpu, io, phaseb) and the audio/cache/io trio's ``SEMANTIC_CASES``,
``TERMINAL_CASE``, ``HOST0_LOG``, ``SPEC`` and ``EXPECTED_CASES``.  The only code
shared across probes here is the sequence-observable reader, which was
byte-identical in the three modules that used it.

A parser asserts the *stream*, never the PSP.  These inputs come from a
hardware-gated probe, so anything unparseable must stay a named failure rather
than a lenient pass.
"""

from __future__ import annotations

from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from functools import lru_cache
import re
from typing import Any, cast

from .protocol import (GE_SOLID_TRIANGLE_CASE, GE_SOLID_TRIANGLE_TEST, ProtocolError,
                       SequenceReport, StreamSpec, TestResult, ge_solid_triangle_input_words,
                       parse_output, parse_sequence)


def _observable(report: SequenceReport, case: str, field: str) -> int | None:
    record = report.results.get(case)
    if record is None:
        return None
    value = dict(record.values).get(field)
    if value is None:
        return None
    return int(value, 0)


def _int_field(values: Mapping[str, int | str], field: str) -> int:
    """Read a numeric field after the parser has validated and converted it."""
    return cast(int, values[field])


# ---------------------------------------------------------------------------
# PSP-AUDIO-001 audio reservation/query probe
#
# The record contract is derived from ``tests/fixtures/psp_oracle/probe.c``
# ``run_audio_query`` at the frozen source commit: four self-contained
# reserve/release cells emitted in order by ``emit_record_extended``, then the
# ``audio-done`` completion sentinel whose ``out0`` is the literal ``4u`` the
# probe emits.  Nothing here is inherited from an earlier manifest.
#
# The audio probe emits per record rather than deferring, because no audio
# observable spans a cell boundary and ``host0:`` I/O cannot alter ``sceAudio``
# channel reservation state.  That is a property of this probe, not a licence to
# log inside any other probe's measured window.
# ---------------------------------------------------------------------------

AUDIO_EXPECTED_TEST_ID = "PSP-AUDIO-001"

AUDIO_SEMANTIC_CASES = (
    "audio-ch-reserve",
    "audio-ch-query-before",
    "audio-ch-output-blocking-0",
    "audio-ch-output-blocking-1",
    "audio-ch-query-after",
    "audio-ch-release",
    "audio-ch-query-released",
    "audio-out2-reserve",
    "audio-out2-query-before",
    "audio-out2-output-blocking",
    "audio-out2-query-after",
    "audio-out2-release",
    "audio-src-reserve",
)
AUDIO_TERMINAL_CASE = "audio-done"

AUDIO_SPEC = StreamSpec(
    test_id=AUDIO_EXPECTED_TEST_ID,
    semantic_cases=AUDIO_SEMANTIC_CASES,
    terminal_case=AUDIO_TERMINAL_CASE,
)
AUDIO_OUT_COUNTS = {
    "audio-ch-reserve": 3,
    "audio-ch-query-before": 2,
    "audio-ch-output-blocking-0": 7,
    "audio-ch-output-blocking-1": 7,
    "audio-ch-query-after": 2,
    "audio-ch-release": 1,
    "audio-ch-query-released": 2,
    "audio-out2-reserve": 2,
    "audio-out2-query-before": 1,
    "audio-out2-output-blocking": 4,
    "audio-out2-query-after": 1,
    "audio-out2-release": 1,
    "audio-src-reserve": 2,
    "audio-done": 1,
}


def _validate_scalar_shape(sequence: SequenceReport,
                           out_counts: dict[str, int]) -> None:
    for case_id, record in sequence.results.items():
        expected = {"result", *(f"out{i}" for i in range(out_counts[case_id]))}
        optional = dict(sequence.spec.fail_optional_fields).get(case_id, frozenset())
        actual = set(dict(record.values))
        if record.status == "FAIL" and actual == expected - optional:
            expected.difference_update(optional)
        _io_fields(sequence.spec.test_id, record, expected, set())


@dataclass(frozen=True)
class AudioQueryReport:
    sequence: SequenceReport
    channel_reserve_rc: int | None
    channel_rest_len: int | None

    @property
    def complete(self) -> bool:
        return self.sequence.complete

    @property
    def terminal_present(self) -> bool:
        return self.sequence.terminal_present

    @property
    def all_passed(self) -> bool:
        return self.sequence.all_passed

    @property
    def record_count(self) -> int:
        return self.sequence.record_count

    @property
    def results(self):
        return self.sequence.results


def parse_audio_query_output(
    text: str, *, require_complete: bool = True
) -> AudioQueryReport:
    """Parse a captured PSP-AUDIO-001 stream from one channel.

    ``require_complete=True`` is complete-or-error.  ``require_complete=False``
    diagnoses an ordered prefix and can never report ``all_passed``.
    """

    sequence = parse_sequence(text, AUDIO_SPEC, require_complete=require_complete)
    _validate_scalar_shape(sequence, AUDIO_OUT_COUNTS)
    return AudioQueryReport(
        sequence=sequence,
        channel_reserve_rc=_observable(sequence, "audio-ch-reserve", "out0"),
        channel_rest_len=_observable(sequence, "audio-ch-query-before", "out0"),
    )


# ---------------------------------------------------------------------------
# PSP-GE-001 raw non-finite input probe
# ---------------------------------------------------------------------------

GE_NAN_WORDS = {
    "qnan": 0x7FC00000,
    "pinf": 0x7F800000,
    "ninf": 0xFF800000,
    "nzero": 0x80000000,
    "denorm": 0x00000001,
}
GE_NAN_MODES = ("screen2d", "clip3d", "litnormal")
GE_NAN_SEMANTIC_CASES = tuple(
    case_id
    for name in GE_NAN_WORDS
    for case_id in (
        f"ge-nan-vfpu-{name}",
        *(f"ge-nan-{mode}-{name}" for mode in GE_NAN_MODES),
    )
)
GE_NAN_SPEC = StreamSpec(
    test_id="PSP-GE-001",
    semantic_cases=GE_NAN_SEMANTIC_CASES,
    terminal_case="ge-nan-done",
)
GE_NAN_OUT_COUNTS = {
    **{f"ge-nan-vfpu-{name}": 3 for name in GE_NAN_WORDS},
    **{
        f"ge-nan-{mode}-{name}": 4
        for name in GE_NAN_WORDS
        for mode in GE_NAN_MODES
    },
    "ge-nan-done": 1,
}


def parse_ge_nan_output(text: str, *, require_complete: bool = True) -> SequenceReport:
    sequence = parse_sequence(text, GE_NAN_SPEC, require_complete=require_complete)
    _validate_scalar_shape(sequence, GE_NAN_OUT_COUNTS)
    for case_id, record in sequence.results.items():
        if case_id == GE_NAN_SPEC.terminal_case:
            continue
        sample = case_id.rsplit("-", 1)[1]
        actual = int(dict(record.values)["out0"], 0)
        if actual != GE_NAN_WORDS[sample]:
            raise ProtocolError(
                f"PSP-GE-001: {case_id} input bits {actual:#010x} do not match "
                f"the named raw input {GE_NAN_WORDS[sample]:#010x}"
            )
    return sequence


# ---------------------------------------------------------------------------
# PSP-VRAM-MIRROR-001 raw EDRAM mirror and depth-buffer observations
# ---------------------------------------------------------------------------

VRAM_MIRROR_BASES = (
    0x04000000, 0x04200000, 0x04400000, 0x04600000,
    0x44000000, 0x44200000, 0x44400000, 0x44600000,
)
VRAM_MIRROR_WRITE_BASES = (
    0x04200000, 0x04400000, 0x04600000,
    0x44200000, 0x44400000, 0x44600000,
)
VRAM_MIRROR_CACHED_ALIAS_COUNT = len(VRAM_MIRROR_BASES) // 2
VRAM_MIRROR_BYTES = 0x00200000
VRAM_MIRROR_ROW_BYTES = 0x400
VRAM_MIRROR_ROW_WORDS = VRAM_MIRROR_ROW_BYTES // 4
VRAM_MIRROR_DENSE_OFFSET = 0x00088000
VRAM_MIRROR_DENSE_ROWS = 8
VRAM_MIRROR_PAIR_BASES = (0x00000000, 0x00044000, 0x00100000, 0x001FF800)
VRAM_MIRROR_PAIR_ROWS = 2
VRAM_MIRROR_SWEEP_FIRST_BIT = 2
VRAM_MIRROR_SWEEP_LAST_BIT = 20
VRAM_MIRROR_SAMPLE_CHUNK_WORDS = 8
VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT = (
    VRAM_MIRROR_DENSE_ROWS * VRAM_MIRROR_ROW_WORDS
    + len(VRAM_MIRROR_PAIR_BASES) * VRAM_MIRROR_PAIR_ROWS * VRAM_MIRROR_ROW_WORDS
    + 2 * (VRAM_MIRROR_SWEEP_LAST_BIT - VRAM_MIRROR_SWEEP_FIRST_BIT + 1)
)
VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT = (
    (VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT + VRAM_MIRROR_SAMPLE_CHUNK_WORDS - 1)
    // VRAM_MIRROR_SAMPLE_CHUNK_WORDS
)
VRAM_MIRROR_WRITE_OFFSETS = (0x000100, 0x044100, 0x088100)
VRAM_MIRROR_MARKER_PREFIX = 0xB6000000
VRAM_MIRROR_PATTERN_PREFIX = 0xA5000000
VRAM_MIRROR_FRAME_BYTES = 512 * 272 * 2
VRAM_MIRROR_DEPTH_STRIDE = 512
VRAM_MIRROR_DEPTH_ROWS = (0, 7, 8, 9, 15, 16, 100, 101, 108, 109)
VRAM_MIRROR_DEPTH_ROW_COUNT = len(VRAM_MIRROR_DEPTH_ROWS)
VRAM_MIRROR_DEPTH_ALIASES = (VRAM_MIRROR_BASES[4], VRAM_MIRROR_BASES[5])
VRAM_MIRROR_DEPTH_CHUNK_PIXELS = 32
VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT = (
    VRAM_MIRROR_DEPTH_STRIDE // VRAM_MIRROR_DEPTH_CHUNK_PIXELS
)
VRAM_MIRROR_COLOR_ROWS = (0, 8, 100)
VRAM_MIRROR_COLOR_CHUNK_PIXELS = 64
VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT = (
    VRAM_MIRROR_DEPTH_STRIDE // VRAM_MIRROR_COLOR_CHUNK_PIXELS
)
VRAM_MIRROR_COLOR_ALIAS = VRAM_MIRROR_BASES[4]
VRAM_MIRROR_CLEAR_DEPTH = 0x5A5A
VRAM_MIRROR_DEPTH_FUNCTION_ALWAYS = 1
VRAM_MIRROR_DEPTH_MASK_WRITE_ENABLE = 0
VRAM_MIRROR_DEPTH_RANGE_NEAR = 0xFFFF
VRAM_MIRROR_DEPTH_RANGE_FAR = 0
VRAM_MIRROR_GU_SPRITES = 6
VRAM_MIRROR_GU_VERTEX_TYPE = (7 << 2) | (2 << 7) | (1 << 23)
VRAM_MIRROR_GE_SYNC_CASES = (
    ("vram-ge-clear-sync", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
    ("vram-ge-sprite-a-sync", 1, 0, 0, 0x1111, 32, 16, 0x1111,
     0xFFFF0000, 2, VRAM_MIRROR_GU_SPRITES, VRAM_MIRROR_GU_VERTEX_TYPE),
    ("vram-ge-sprite-b-sync", 2, 64, 8, 0x2222, 96, 12, 0x2222,
     0xFF00FF00, 2, VRAM_MIRROR_GU_SPRITES, VRAM_MIRROR_GU_VERTEX_TYPE),
    ("vram-ge-sprite-c-sync", 3, 200, 100, 0x3333, 208, 101, 0x3333,
     0xFF0000FF, 2, VRAM_MIRROR_GU_SPRITES, VRAM_MIRROR_GU_VERTEX_TYPE),
)
VRAM_MIRROR_GE_SYNC_OUT_COUNT = 27
VRAM_MIRROR_INFO_FIELDS = (
    "cached_base", "uncached_base", "display_offset", "display_bytes",
    "display_stride", "display_format", "color_offset", "color_frame_bytes",
    "depth_offset", "depth_frame_bytes", "vram_bytes", "cpu_sample_word_count",
    "cpu_dense_offset", "cpu_dense_rows", "cpu_row_bytes", "cpu_pair_region_count",
    "cpu_pair_rows", "cpu_sweep_first_bit", "cpu_sweep_last_bit",
    "write_alias_count", "write_sample_count", "write_offset_0", "write_offset_1",
    "write_offset_2", "write_scan_bytes", "depth_stride", "depth_row_count",
    *(f"depth_row_y{row}" for row in range(VRAM_MIRROR_DEPTH_ROW_COUNT)),
    "depth_alias_count", "depth_chunk_pixels", "color_row_count",
    *(f"color_row_y{row}" for row in range(len(VRAM_MIRROR_COLOR_ROWS))),
    "color_chunk_pixels",
    "depth_test_enabled", "depth_function", "depth_mask", "depth_range_near",
    "depth_range_far", "clear_depth", "pattern_prefix", "marker_prefix",
    "cached_alias_count",
)
VRAM_MIRROR_INFO_OUT_COUNT = len(VRAM_MIRROR_INFO_FIELDS)
VRAM_MIRROR_SEMANTIC_CASES = (
    ("vram-mirror-info",)
    + tuple(
        f"vram-cpu-pattern-{chunk:03d}"
        for chunk in range(VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT)
    )
    + tuple(
        f"vram-cpu-write-mirror-{alias:02d}-{sample:02d}"
        for alias in range(len(VRAM_MIRROR_WRITE_BASES))
        for sample in range(len(VRAM_MIRROR_WRITE_OFFSETS))
    )
    + tuple(
        sync_case[0] for sync_case in VRAM_MIRROR_GE_SYNC_CASES
    )
    + tuple(
        f"vram-ge-depth-row{row}-{chunk:02d}"
        for row in range(len(VRAM_MIRROR_DEPTH_ROWS))
        for chunk in range(VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT)
    )
    + tuple(
        f"vram-ge-color-row{row}-{chunk:02d}"
        for row in range(len(VRAM_MIRROR_COLOR_ROWS))
        for chunk in range(VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT)
    )
    + ("vram-restore",)
)
VRAM_MIRROR_SPEC = StreamSpec(
    test_id="PSP-VRAM-MIRROR-001",
    semantic_cases=VRAM_MIRROR_SEMANTIC_CASES,
    terminal_case="vram-mirror-done",
)
VRAM_MIRROR_OUT_COUNTS = {
    "vram-mirror-info": VRAM_MIRROR_INFO_OUT_COUNT,
    **{
        f"vram-cpu-pattern-{chunk:03d}":
            min(
                VRAM_MIRROR_SAMPLE_CHUNK_WORDS,
                VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT
                - chunk * VRAM_MIRROR_SAMPLE_CHUNK_WORDS,
            ) * len(VRAM_MIRROR_BASES) * 2
        for chunk in range(VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT)
    },
    **{
        f"vram-cpu-write-mirror-{alias:02d}-{sample:02d}": 4
        for alias in range(len(VRAM_MIRROR_WRITE_BASES))
        for sample in range(len(VRAM_MIRROR_WRITE_OFFSETS))
    },
    **{
        sync_case[0]: VRAM_MIRROR_GE_SYNC_OUT_COUNT
        for sync_case in VRAM_MIRROR_GE_SYNC_CASES
    },
    **{
        f"vram-ge-depth-row{row}-{chunk:02d}":
            VRAM_MIRROR_DEPTH_CHUNK_PIXELS * len(VRAM_MIRROR_DEPTH_ALIASES) * 2
        for row in range(len(VRAM_MIRROR_DEPTH_ROWS))
        for chunk in range(VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT)
    },
    **{
        f"vram-ge-color-row{row}-{chunk:02d}":
            VRAM_MIRROR_COLOR_CHUNK_PIXELS * 2
        for row in range(len(VRAM_MIRROR_COLOR_ROWS))
        for chunk in range(VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT)
    },
    "vram-restore": 5,
    "vram-mirror-done": 1,
}


@lru_cache(maxsize=2048)
def _vram_mirror_values(record: TestResult) -> Mapping[str, str]:
    """Return one parsed field map per immutable record."""

    return dict(record.values)


def _vram_mirror_integer(record: TestResult, field: str) -> int:
    try:
        value = int(_vram_mirror_values(record)[field], 0)
    except (KeyError, ValueError) as exc:
        raise ProtocolError(
            f"PSP-VRAM-MIRROR-001: {record.case_id} {field} is not an integer"
        ) from exc
    if not 0 <= value <= 0xFFFFFFFF:
        raise ProtocolError(
            f"PSP-VRAM-MIRROR-001: {record.case_id} {field} is outside a raw word"
        )
    return value


def _validate_vram_mirror_shapes(sequence: SequenceReport) -> None:
    for case_id, record in sequence.results.items():
        values = dict(record.values)
        if record.status == "SKIP":
            expected = {"result"}
            if case_id == VRAM_MIRROR_SPEC.terminal_case:
                expected.add("out0")
        else:
            expected = {
                "result",
                *(f"out{index}" for index in range(VRAM_MIRROR_OUT_COUNTS[case_id])),
            }
        if set(values) != expected:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {case_id} fields must be "
                f"{sorted(expected)}, got {sorted(values)}"
            )
        for field in values:
            _vram_mirror_integer(record, field)


def _vram_mirror_sample_offsets() -> tuple[int, ...]:
    offsets = [
        VRAM_MIRROR_DENSE_OFFSET + word * 4
        for word in range(VRAM_MIRROR_DENSE_ROWS * VRAM_MIRROR_ROW_WORDS)
    ]
    for base in VRAM_MIRROR_PAIR_BASES:
        for row in range(VRAM_MIRROR_PAIR_ROWS):
            offsets.extend(
                base + row * VRAM_MIRROR_ROW_BYTES + word * 4
                for word in range(VRAM_MIRROR_ROW_WORDS)
            )
    for bit in range(VRAM_MIRROR_SWEEP_FIRST_BIT, VRAM_MIRROR_SWEEP_LAST_BIT + 1):
        power = 1 << bit
        offsets.extend((VRAM_MIRROR_DENSE_OFFSET ^ power, power))
    if len(offsets) != VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT:
        raise ProtocolError("PSP-VRAM-MIRROR-001: sample plan count is inconsistent")
    return tuple(offsets)


def _vram_mirror_validate_address_pairs(
    record: TestResult, expected_addresses: tuple[int, ...], *, value_max: int = 0xFFFFFFFF
) -> None:
    for index, expected_address in enumerate(expected_addresses):
        address = _vram_mirror_integer(record, f"out{index * 2}")
        sample = _vram_mirror_integer(record, f"out{index * 2 + 1}")
        if address != expected_address:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {record.case_id} out{index * 2} "
                f"must name address {expected_address:#010x}, got {address:#010x}"
            )
        if sample > value_max:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {record.case_id} raw sample "
                f"{sample:#010x} exceeds {value_max:#x}"
            )


def parse_vram_mirror_output(
    text: str, *, require_complete: bool = True
) -> SequenceReport:
    """Parse raw VRAM mirror observations without asserting hardware values."""

    sequence = parse_sequence(text, VRAM_MIRROR_SPEC, require_complete=require_complete)
    _validate_vram_mirror_shapes(sequence)
    info_record = sequence.results.get("vram-mirror-info")
    if info_record is None:
        return sequence
    if info_record.status == "SKIP":
        if any(
            record.status != "SKIP"
            for case_id, record in sequence.results.items()
            if case_id != "vram-mirror-info"
        ):
            raise ProtocolError("PSP-VRAM-MIRROR-001: skipped setup has measured records")
        return sequence
    if info_record.status != "PASS":
        raise ProtocolError("PSP-VRAM-MIRROR-001: setup must PASS or SKIP")

    info_words = tuple(
        _vram_mirror_integer(info_record, f"out{index}")
        for index in range(VRAM_MIRROR_INFO_OUT_COUNT)
    )
    info = dict(zip(VRAM_MIRROR_INFO_FIELDS, info_words, strict=True))
    cached_base = info["cached_base"]
    uncached_base = info["uncached_base"]
    display_offset = info["display_offset"]
    display_bytes = info["display_bytes"]
    display_stride = info["display_stride"]
    display_format = info["display_format"]
    color_offset = info["color_offset"]
    depth_offset = info["depth_offset"]
    frame_bytes = info["color_frame_bytes"]
    if cached_base != VRAM_MIRROR_BASES[0] or uncached_base != VRAM_MIRROR_BASES[4]:
        raise ProtocolError("PSP-VRAM-MIRROR-001: base address fields are not PSP VRAM aliases")
    if (
        display_bytes == 0
        or display_stride == 0
        or display_format > 3
        or display_offset + display_bytes > VRAM_MIRROR_BYTES
    ):
        raise ProtocolError("PSP-VRAM-MIRROR-001: display span is outside 2 MiB VRAM")
    display_bytes_per_pixel = 4 if display_format == 3 else 2
    if display_bytes != display_stride * 272 * display_bytes_per_pixel:
        raise ProtocolError("PSP-VRAM-MIRROR-001: display span does not match its format")
    if (
        color_offset % VRAM_MIRROR_ROW_BYTES != 0
        or color_offset < display_offset + display_bytes
        or frame_bytes != VRAM_MIRROR_FRAME_BYTES
        or info["depth_frame_bytes"] != VRAM_MIRROR_FRAME_BYTES
        or depth_offset != color_offset + frame_bytes
        or depth_offset + info["depth_frame_bytes"] > VRAM_MIRROR_BYTES
    ):
        raise ProtocolError("PSP-VRAM-MIRROR-001: scratch color/depth spans are invalid")
    expected_info = {
        "vram_bytes": VRAM_MIRROR_BYTES,
        "cpu_sample_word_count": VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT,
        "cpu_dense_offset": VRAM_MIRROR_DENSE_OFFSET,
        "cpu_dense_rows": VRAM_MIRROR_DENSE_ROWS,
        "cpu_row_bytes": VRAM_MIRROR_ROW_BYTES,
        "cpu_pair_region_count": len(VRAM_MIRROR_PAIR_BASES),
        "cpu_pair_rows": VRAM_MIRROR_PAIR_ROWS,
        "cpu_sweep_first_bit": VRAM_MIRROR_SWEEP_FIRST_BIT,
        "cpu_sweep_last_bit": VRAM_MIRROR_SWEEP_LAST_BIT,
        "write_alias_count": len(VRAM_MIRROR_WRITE_BASES),
        "write_sample_count": len(VRAM_MIRROR_WRITE_OFFSETS),
        "write_offset_0": VRAM_MIRROR_WRITE_OFFSETS[0],
        "write_offset_1": VRAM_MIRROR_WRITE_OFFSETS[1],
        "write_offset_2": VRAM_MIRROR_WRITE_OFFSETS[2],
        "write_scan_bytes": VRAM_MIRROR_BYTES,
        "depth_stride": VRAM_MIRROR_DEPTH_STRIDE,
        "depth_row_count": len(VRAM_MIRROR_DEPTH_ROWS),
        **{
            f"depth_row_y{row}": y
            for row, y in enumerate(VRAM_MIRROR_DEPTH_ROWS)
        },
        "depth_alias_count": len(VRAM_MIRROR_DEPTH_ALIASES),
        "depth_chunk_pixels": VRAM_MIRROR_DEPTH_CHUNK_PIXELS,
        "color_row_count": len(VRAM_MIRROR_COLOR_ROWS),
        **{
            f"color_row_y{row}": y
            for row, y in enumerate(VRAM_MIRROR_COLOR_ROWS)
        },
        "color_chunk_pixels": VRAM_MIRROR_COLOR_CHUNK_PIXELS,
        "depth_test_enabled": 1,
        "depth_function": VRAM_MIRROR_DEPTH_FUNCTION_ALWAYS,
        "depth_mask": VRAM_MIRROR_DEPTH_MASK_WRITE_ENABLE,
        "depth_range_near": VRAM_MIRROR_DEPTH_RANGE_NEAR,
        "depth_range_far": VRAM_MIRROR_DEPTH_RANGE_FAR,
        "clear_depth": VRAM_MIRROR_CLEAR_DEPTH,
        "pattern_prefix": VRAM_MIRROR_PATTERN_PREFIX,
        "marker_prefix": VRAM_MIRROR_MARKER_PREFIX,
        "cached_alias_count": VRAM_MIRROR_CACHED_ALIAS_COUNT,
    }
    if any(info[field] != expected for field, expected in expected_info.items()):
        raise ProtocolError("PSP-VRAM-MIRROR-001: probe plan metadata does not match the contract")
    write_offsets = tuple(info[f"write_offset_{index}"]
                          for index in range(len(VRAM_MIRROR_WRITE_OFFSETS)))
    if (
        len(set(write_offsets)) != len(write_offsets)
        or any(offset & 3 or offset >= 0x00100000 for offset in write_offsets)
    ):
        raise ProtocolError("PSP-VRAM-MIRROR-001: write scan offsets are invalid")

    sample_offsets = _vram_mirror_sample_offsets()
    for chunk in range(VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT):
        first = chunk * VRAM_MIRROR_SAMPLE_CHUNK_WORDS
        offsets = sample_offsets[first:first + VRAM_MIRROR_SAMPLE_CHUNK_WORDS]
        record = sequence.results[f"vram-cpu-pattern-{chunk:03d}"]
        addresses = tuple(
            alias + offset for offset in offsets for alias in VRAM_MIRROR_BASES
        )
        _vram_mirror_validate_address_pairs(record, addresses)

    write_offsets = tuple(info[f"write_offset_{index}"]
                          for index in range(len(VRAM_MIRROR_WRITE_OFFSETS)))
    for alias_index, write_base in enumerate(VRAM_MIRROR_WRITE_BASES):
        for sample_index, offset in enumerate(write_offsets):
            record = sequence.results[
                f"vram-cpu-write-mirror-{alias_index:02d}-{sample_index:02d}"
            ]
            values = tuple(
                _vram_mirror_integer(record, f"out{index}") for index in range(4)
            )
            expected_address = write_base + offset
            expected_marker = (
                VRAM_MIRROR_MARKER_PREFIX | (alias_index << 20) | offset
            )
            if values[0:2] != (expected_address, expected_marker):
                raise ProtocolError(
                    f"PSP-VRAM-MIRROR-001: {record.case_id} write address/marker "
                    "does not match the named mirror write"
                )
            found_offset, found_count = values[2:4]
            if found_count > VRAM_MIRROR_BYTES // 4:
                raise ProtocolError(
                    f"PSP-VRAM-MIRROR-001: {record.case_id} match count exceeds VRAM"
                )
            if found_count == 0:
                if found_offset != 0xFFFFFFFF:
                    raise ProtocolError(
                        f"PSP-VRAM-MIRROR-001: {record.case_id} no-match sentinel is invalid"
                    )
            elif found_offset == 0xFFFFFFFF or found_offset & 3 or found_offset >= VRAM_MIRROR_BYTES:
                raise ProtocolError(
                    f"PSP-VRAM-MIRROR-001: {record.case_id} first match offset is invalid"
                )

    for sync_case in VRAM_MIRROR_GE_SYNC_CASES:
        case_id = sync_case[0]
        record = sequence.results[case_id]
        if record.status == "SKIP":
            continue
        values = tuple(
            _vram_mirror_integer(record, f"out{index}")
            for index in range(VRAM_MIRROR_GE_SYNC_OUT_COUNT)
        )
        if values[7:16] != (
            VRAM_MIRROR_CACHED_ALIAS_COUNT,
            depth_offset,
            VRAM_MIRROR_DEPTH_STRIDE,
            info["depth_range_near"],
            info["depth_range_far"],
            info["depth_function"],
            info["depth_mask"],
            info["depth_test_enabled"],
            info["clear_depth"],
        ):
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {case_id} GE state metadata disagrees with setup"
            )
        if values[16:] != sync_case[1:]:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {case_id} operation/vertex metadata is invalid"
            )
        if values[4] > 1 or values[6] > 1:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {case_id} idle fields are not booleans"
            )

    depth_rows_y = tuple(info[f"depth_row_y{row}"]
                         for row in range(VRAM_MIRROR_DEPTH_ROW_COUNT))
    for row, y in enumerate(depth_rows_y):
        for chunk in range(VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT):
            record = sequence.results[f"vram-ge-depth-row{row}-{chunk:02d}"]
            if record.status == "SKIP":
                continue
            offsets = tuple(
                depth_offset + (y * VRAM_MIRROR_DEPTH_STRIDE
                                + chunk * VRAM_MIRROR_DEPTH_CHUNK_PIXELS + pixel) * 2
                for pixel in range(VRAM_MIRROR_DEPTH_CHUNK_PIXELS)
            )
            addresses = tuple(
                alias + offset
                for offset in offsets
                for alias in VRAM_MIRROR_DEPTH_ALIASES
            )
            _vram_mirror_validate_address_pairs(record, addresses, value_max=0xFFFF)

    for row, y in enumerate(VRAM_MIRROR_COLOR_ROWS):
        for chunk in range(VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT):
            record = sequence.results[f"vram-ge-color-row{row}-{chunk:02d}"]
            if record.status == "SKIP":
                continue
            offsets = tuple(
                color_offset + (
                    y * VRAM_MIRROR_DEPTH_STRIDE
                    + chunk * VRAM_MIRROR_COLOR_CHUNK_PIXELS + pixel
                ) * 2
                for pixel in range(VRAM_MIRROR_COLOR_CHUNK_PIXELS)
            )
            addresses = tuple(VRAM_MIRROR_COLOR_ALIAS + offset for offset in offsets)
            _vram_mirror_validate_address_pairs(record, addresses, value_max=0xFFFF)

    restore = sequence.results["vram-restore"]
    if restore.status != "SKIP":
        restore_values = tuple(
            _vram_mirror_integer(restore, f"out{index}") for index in range(5)
        )
        if restore_values[0:2] != (VRAM_MIRROR_BASES[4], VRAM_MIRROR_BYTES):
            raise ProtocolError("PSP-VRAM-MIRROR-001: restore record does not cover all VRAM")
        if restore_values[2] != 2 * VRAM_MIRROR_CACHED_ALIAS_COUNT:
            raise ProtocolError(
                "PSP-VRAM-MIRROR-001: restore record must maintain every cached VRAM alias"
            )
        if restore_values[4] > 1:
            raise ProtocolError("PSP-VRAM-MIRROR-001: restore GE idle field is not boolean")
        if restore.status == "PASS" and restore_values[3] != 0:
            raise ProtocolError("PSP-VRAM-MIRROR-001: passing restore has byte mismatches")
        done = sequence.results[VRAM_MIRROR_SPEC.terminal_case]
        if restore.status != "PASS" and done.status == "PASS":
            raise ProtocolError("PSP-VRAM-MIRROR-001: terminal PASS contradicts failed restore")
    done = sequence.results[VRAM_MIRROR_SPEC.terminal_case]
    if done.status != "SKIP" and _vram_mirror_integer(done, "out0") != len(
        VRAM_MIRROR_SEMANTIC_CASES
    ):
        raise ProtocolError("PSP-VRAM-MIRROR-001: terminal record count is invalid")
    return sequence


@dataclass(frozen=True)
class VramMirrorAddressTransform:
    """Affine VRAM byte-offset mapping learned from position-encoded CPU reads.

    ``column_map[b]`` is the output bit mask contributed by input bit ``b``.
    The probe samples word-aligned offsets, so columns 0 and 1 are deliberately
    ``None`` rather than guessed from the unmeasured sub-word bits.
    """

    alias_base: int
    constant: int
    column_map: tuple[int | None, ...]
    sample_count: int

    def apply(self, offset: int) -> int:
        if offset < 0 or offset >= VRAM_MIRROR_BYTES or offset & 3:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: alias {self.alias_base:#010x} "
                f"cannot map unmeasured/non-VRAM offset {offset:#x}"
            )
        physical = self.constant
        for bit in range(2, VRAM_MIRROR_BYTES.bit_length() - 1):
            if offset & (1 << bit):
                column = self.column_map[bit]
                if column is None:
                    raise ProtocolError(
                        f"PSP-VRAM-MIRROR-001: alias {self.alias_base:#010x} "
                        f"has no measured column for bit {bit}"
                    )
                physical ^= column
        if physical < 0 or physical >= VRAM_MIRROR_BYTES:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: alias {self.alias_base:#010x} "
                f"mapped outside VRAM to {physical:#x}"
            )
        return physical


@dataclass(frozen=True)
class VramMirrorWriteLanding:
    case_id: str
    alias_base: int
    requested_offset: int
    predicted_offset: int
    marker: int
    first_found_offset: int | None
    found_count: int

    @property
    def unique_match_agrees_with_read_transform(self) -> bool | None:
        if self.found_count != 1:
            return None
        return self.first_found_offset == self.predicted_offset


@dataclass(frozen=True)
class VramMirrorDepthStorage:
    relative_xor_candidates: tuple[int, ...]
    absolute_xor_candidates: tuple[int, ...]
    observed_sprite_pixels: int
    alias_crosschecked_words: int

    @staticmethod
    def _common_bits(candidates: tuple[int, ...]) -> int:
        if not candidates:
            return 0
        common = candidates[0]
        for candidate in candidates[1:]:
            common &= candidate
        return common

    @property
    def relative_xor_common_bits(self) -> int:
        return self._common_bits(self.relative_xor_candidates)

    @property
    def absolute_xor_common_bits(self) -> int:
        return self._common_bits(self.absolute_xor_candidates)

    @property
    def absolute_vs_relative_scope_ambiguous(self) -> bool:
        return self.relative_xor_candidates == self.absolute_xor_candidates


@dataclass(frozen=True)
class VramMirrorAnalysis:
    address_transforms: tuple[VramMirrorAddressTransform, ...]
    write_landings: tuple[VramMirrorWriteLanding, ...]
    depth_storage: VramMirrorDepthStorage


def _vram_mirror_affine_transforms(
    sequence: SequenceReport,
) -> tuple[VramMirrorAddressTransform, ...]:
    info_record = sequence.results["vram-mirror-info"]
    info = {
        name: _vram_mirror_integer(info_record, f"out{index}")
        for index, name in enumerate(VRAM_MIRROR_INFO_FIELDS)
    }
    pattern_prefix = info["pattern_prefix"]
    offset_mask = VRAM_MIRROR_BYTES - 1
    prefix_mask = 0xFFFFFFFF ^ offset_mask
    observations: list[dict[int, int]] = [dict() for _ in VRAM_MIRROR_BASES]

    sample_offsets = _vram_mirror_sample_offsets()
    for chunk in range(VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT):
        first = chunk * VRAM_MIRROR_SAMPLE_CHUNK_WORDS
        offsets = sample_offsets[first:first + VRAM_MIRROR_SAMPLE_CHUNK_WORDS]
        record = sequence.results[f"vram-cpu-pattern-{chunk:03d}"]
        if record.status != "PASS":
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: cannot analyze {record.case_id} with "
                f"status {record.status}"
            )
        for word_index, offset in enumerate(offsets):
            for alias_index, alias_base in enumerate(VRAM_MIRROR_BASES):
                output_index = (word_index * len(VRAM_MIRROR_BASES) + alias_index) * 2
                address = _vram_mirror_integer(record, f"out{output_index}")
                value = _vram_mirror_integer(record, f"out{output_index + 1}")
                if address != alias_base + offset:
                    raise ProtocolError(
                        f"PSP-VRAM-MIRROR-001: {record.case_id} address changed "
                        f"while analyzing alias {alias_base:#010x}"
                    )
                physical = value & offset_mask
                if value != (pattern_prefix | physical) or value & prefix_mask != pattern_prefix:
                    raise ProtocolError(
                        f"PSP-VRAM-MIRROR-001: {record.case_id} value does not carry "
                        f"the position pattern for alias {alias_base:#010x}"
                    )
                previous = observations[alias_index].setdefault(offset, physical)
                if previous != physical:
                    raise ProtocolError(
                        f"PSP-VRAM-MIRROR-001: alias {alias_base:#010x} maps "
                        f"offset {offset:#x} inconsistently"
                    )

    basis_offsets = (0,) + tuple(
        1 << bit for bit in range(2, VRAM_MIRROR_BYTES.bit_length() - 1)
    )
    transforms: list[VramMirrorAddressTransform] = []
    for alias_index, alias_base in enumerate(VRAM_MIRROR_BASES):
        mapping = observations[alias_index]
        missing = tuple(offset for offset in basis_offsets if offset not in mapping)
        if missing:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: alias {alias_base:#010x} lacks affine "
                f"basis samples {tuple(hex(offset) for offset in missing)}"
            )
        constant = mapping[0]
        columns: list[int | None] = [None, None]
        columns.extend(mapping[1 << bit] ^ constant for bit in range(2, 21))
        for offset, physical in mapping.items():
            predicted = constant
            for bit in range(2, 21):
                if offset & (1 << bit):
                    column = columns[bit]
                    if column is None:
                        raise ProtocolError(
                            "PSP-VRAM-MIRROR-001: affine column map is incomplete"
                        )
                    predicted ^= column
            if predicted != physical:
                raise ProtocolError(
                    f"PSP-VRAM-MIRROR-001: alias {alias_base:#010x} is not affine "
                    f"over GF(2) at offset {offset:#x}"
                )
        transforms.append(VramMirrorAddressTransform(
            alias_base=alias_base,
            constant=constant,
            column_map=tuple(columns),
            sample_count=len(mapping),
        ))
    return tuple(transforms)


def _vram_mirror_depth_storage(
    sequence: SequenceReport,
    info: dict[str, int],
    transforms: dict[int, VramMirrorAddressTransform],
) -> VramMirrorDepthStorage:
    depth_offset = info["depth_offset"]
    row_bytes = VRAM_MIRROR_DEPTH_STRIDE * 2
    depth_rows = tuple(
        info[f"depth_row_y{row}"] for row in range(VRAM_MIRROR_DEPTH_ROW_COUNT)
    )
    samples: dict[int, dict[tuple[int, int], int]] = {
        alias: {} for alias in VRAM_MIRROR_DEPTH_ALIASES
    }
    for row_index, y in enumerate(depth_rows):
        for chunk in range(VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT):
            record = sequence.results[f"vram-ge-depth-row{row_index}-{chunk:02d}"]
            if record.status != "PASS":
                raise ProtocolError(
                    f"PSP-VRAM-MIRROR-001: cannot analyze {record.case_id} with "
                    f"status {record.status}"
                )
            for pixel in range(VRAM_MIRROR_DEPTH_CHUNK_PIXELS):
                x = chunk * VRAM_MIRROR_DEPTH_CHUNK_PIXELS + pixel
                logical_offset = depth_offset + y * row_bytes + 2 * x
                for alias_index, alias_base in enumerate(VRAM_MIRROR_DEPTH_ALIASES):
                    output_index = (pixel * len(VRAM_MIRROR_DEPTH_ALIASES) + alias_index) * 2
                    address = _vram_mirror_integer(record, f"out{output_index}")
                    value = _vram_mirror_integer(record, f"out{output_index + 1}")
                    if address != alias_base + logical_offset:
                        raise ProtocolError(
                            f"PSP-VRAM-MIRROR-001: {record.case_id} has a wrong depth address"
                        )
                    samples[alias_base][(y, x)] = value

    sprite_sources: dict[int, tuple[int, ...]] = {}
    for sync_case in VRAM_MIRROR_GE_SYNC_CASES:
        operation = sync_case[1]
        if operation == 0:
            continue
        x0, y0, z0, x1, y1, z1 = sync_case[2:8]
        if z0 != z1 or x0 >= x1 or y0 >= y1:
            raise ProtocolError(
                f"PSP-VRAM-MIRROR-001: {sync_case[0]} does not describe a flat-Z sprite"
            )
        if z0 in sprite_sources:
            raise ProtocolError(
                "PSP-VRAM-MIRROR-001: sprite Z values must distinguish the probe sprites"
            )
        sprite_sources[z0] = tuple(
            row * row_bytes + 2 * x
            for row in range(y0, y1)
            for x in range(x0, x1)
        )
    sprite_z_values = frozenset(sprite_sources)
    base_samples = samples[VRAM_MIRROR_BASES[4]]
    observed_hits = {
        (y, x, value)
        for (y, x), value in base_samples.items()
        if value in sprite_z_values
    }
    observed_z_values = frozenset(value for _y, _x, value in observed_hits)
    if observed_z_values != sprite_z_values:
        raise ProtocolError(
            "PSP-VRAM-MIRROR-001: sampled base rows do not contain every raw-Z sprite"
        )

    relative_candidates: set[int] | None = None
    absolute_candidates: set[int] | None = None
    for y, x, z_value in observed_hits:
        observed_linear = y * row_bytes + 2 * x
        source_offsets = sprite_sources[z_value]
        relative_for_hit = {observed_linear ^ source for source in source_offsets}
        absolute_for_hit = {
            (depth_offset + observed_linear) ^ (depth_offset + source)
            for source in source_offsets
        }
        relative_candidates = (
            relative_for_hit if relative_candidates is None
            else relative_candidates & relative_for_hit
        )
        absolute_candidates = (
            absolute_for_hit if absolute_candidates is None
            else absolute_candidates & absolute_for_hit
        )

    if not relative_candidates or not absolute_candidates:
        raise ProtocolError(
            "PSP-VRAM-MIRROR-001: raw-Z sprites do not share one depth-storage XOR"
        )

    def matches_sampled_depth(candidate: int, *, absolute: bool) -> tuple[bool, dict[int, int]]:
        expected_by_physical: dict[int, int] = {}
        for z_value, source_offsets in sprite_sources.items():
            for source in source_offsets:
                physical = (
                    (depth_offset + source) ^ candidate
                    if absolute else depth_offset + (source ^ candidate)
                )
                if physical < depth_offset or physical >= depth_offset + info["depth_frame_bytes"]:
                    return False, {}
                previous = expected_by_physical.setdefault(physical, z_value)
                if previous != z_value:
                    return False, {}
        predicted_hits: set[tuple[int, int, int]] = set()
        sampled_rows = set(depth_rows)
        for physical, z_value in expected_by_physical.items():
            linear = physical - depth_offset
            if linear & 1:
                return False, {}
            y, row_byte_offset = divmod(linear, row_bytes)
            x, pixel_remainder = divmod(row_byte_offset, 2)
            if pixel_remainder or x >= VRAM_MIRROR_DEPTH_STRIDE:
                return False, {}
            if y in sampled_rows:
                predicted_hits.add((y, x, z_value))
        if predicted_hits != observed_hits:
            return False, {}
        for (y, x), value in base_samples.items():
            physical = depth_offset + y * row_bytes + 2 * x
            expected = expected_by_physical.get(physical)
            if expected is not None and value != expected:
                return False, {}
            if value in sprite_z_values and expected != value:
                return False, {}

        mirror_transform = transforms[VRAM_MIRROR_DEPTH_ALIASES[1]]
        mirror_samples = samples[VRAM_MIRROR_DEPTH_ALIASES[1]]
        for (y, x), value in mirror_samples.items():
            virtual = depth_offset + y * row_bytes + 2 * x
            if virtual & 3:
                continue
            physical = mirror_transform.apply(virtual)
            expected = expected_by_physical.get(physical)
            if expected is not None and value != expected:
                return False, {}
            if value in sprite_z_values and expected != value:
                return False, {}
        return True, expected_by_physical

    relative_matches: list[int] = []
    absolute_matches: list[int] = []
    for candidate in sorted(relative_candidates):
        if matches_sampled_depth(candidate, absolute=False)[0]:
            relative_matches.append(candidate)
    for candidate in sorted(absolute_candidates):
        if matches_sampled_depth(candidate, absolute=True)[0]:
            absolute_matches.append(candidate)
    if not relative_matches or not absolute_matches:
        raise ProtocolError(
            "PSP-VRAM-MIRROR-001: depth-storage XOR candidates do not explain "
            "the sampled raw-Z rows"
        )

    alias_crosschecked_words = 0
    base_by_physical = {
        depth_offset + y * row_bytes + 2 * x: value
        for (y, x), value in base_samples.items()
    }
    mirror_transform = transforms[VRAM_MIRROR_DEPTH_ALIASES[1]]
    mirror_samples = samples[VRAM_MIRROR_DEPTH_ALIASES[1]]
    for (y, x), value in mirror_samples.items():
        virtual = depth_offset + y * row_bytes + 2 * x
        if virtual & 3:
            continue
        physical = mirror_transform.apply(virtual)
        base_value = base_by_physical.get(physical)
        if base_value is not None:
            if value != base_value:
                raise ProtocolError(
                    "PSP-VRAM-MIRROR-001: 0x44200000 depth sample disagrees with "
                    "the decoded base alias"
                )
            alias_crosschecked_words += 1

    return VramMirrorDepthStorage(
        relative_xor_candidates=tuple(relative_matches),
        absolute_xor_candidates=tuple(absolute_matches),
        observed_sprite_pixels=len(observed_hits),
        alias_crosschecked_words=alias_crosschecked_words,
    )


def analyze_vram_mirror_run(sequence: SequenceReport) -> VramMirrorAnalysis:
    """Derive alias maps, write landings, and the GE depth XOR from one parsed run.

    This analysis consumes only the position pattern and raw probe outputs. It
    does not compare them with a pinned hardware result; measured expectations
    belong in source-owned tests, while this function reports what each run says.
    """

    if sequence.spec.test_id != VRAM_MIRROR_SPEC.test_id:
        raise ProtocolError(
            f"expected {VRAM_MIRROR_SPEC.test_id}, got {sequence.spec.test_id}"
        )
    if not sequence.complete or not sequence.all_passed:
        raise ProtocolError(
            "PSP-VRAM-MIRROR-001: analysis requires a complete all-PASS run"
        )
    info_record = sequence.results.get("vram-mirror-info")
    if info_record is None or info_record.status != "PASS":
        raise ProtocolError("PSP-VRAM-MIRROR-001: analysis requires PASS setup metadata")
    info = {
        name: _vram_mirror_integer(info_record, f"out{index}")
        for index, name in enumerate(VRAM_MIRROR_INFO_FIELDS)
    }
    transforms = _vram_mirror_affine_transforms(sequence)
    transforms_by_base = {item.alias_base: item for item in transforms}

    write_landings: list[VramMirrorWriteLanding] = []
    write_offsets = tuple(
        info[f"write_offset_{index}"] for index in range(len(VRAM_MIRROR_WRITE_OFFSETS))
    )
    for alias_index, alias_base in enumerate(VRAM_MIRROR_WRITE_BASES):
        transform = transforms_by_base[alias_base]
        for sample_index, requested_offset in enumerate(write_offsets):
            case_id = f"vram-cpu-write-mirror-{alias_index:02d}-{sample_index:02d}"
            record = sequence.results[case_id]
            write_address = _vram_mirror_integer(record, "out0")
            marker = _vram_mirror_integer(record, "out1")
            first = _vram_mirror_integer(record, "out2")
            count = _vram_mirror_integer(record, "out3")
            predicted = transform.apply(requested_offset)
            write_landings.append(VramMirrorWriteLanding(
                case_id=case_id,
                alias_base=alias_base,
                requested_offset=write_address - alias_base,
                predicted_offset=predicted,
                marker=marker,
                first_found_offset=None if count == 0 else first,
                found_count=count,
            ))

    depth_storage = _vram_mirror_depth_storage(sequence, info, transforms_by_base)
    return VramMirrorAnalysis(
        address_transforms=transforms,
        write_landings=tuple(write_landings),
        depth_storage=depth_storage,
    )


# ---------------------------------------------------------------------------
# PSP-DMAC-001 safe alignment/overlap cells and isolated invalid-tail launches
# ---------------------------------------------------------------------------

DMAC_CELL_OFFSETS = (1, 2, 3, 5, 6, 7, 9, 10, 11, 13, 14, 15)
DMAC_OVERLAP_OFFSETS = (1, 2, 3, 7, 15)
DMAC_CELL_SEMANTIC_CASES = tuple(
    [
        f"align-{api}-{side}-{offset:02x}"
        for api in ("memcpy", "try")
        for offset in DMAC_CELL_OFFSETS
        for side in ("src", "dst", "both")
    ]
    + [
        f"overlap-{api}-{direction}-{delta:02x}"
        for api in ("memcpy", "try")
        for delta in DMAC_OVERLAP_OFFSETS
        for direction in ("forward", "backward")
    ]
)
DMAC_CELL_SPEC = StreamSpec(
    test_id="PSP-DMAC-001",
    semantic_cases=DMAC_CELL_SEMANTIC_CASES,
    terminal_case="dmac-cells-done",
)
DMAC_CELL_OUT_COUNTS = {
    **{case_id: 10 for case_id in DMAC_CELL_SEMANTIC_CASES},
    "dmac-cells-done": 1,
}
DMAC_INVALID_K = 0xC000
DMAC_INVALID_DELTAS = (1, 4, 0x1000, 0x2000)
DMAC_INVALID_POST_GUARD_BYTES = 0x1000
DMAC_INVALID_OVERFLOW_BAND_BYTES = 0x2000


@dataclass(frozen=True)
class DmacInvalidLaunch:
    tier: str
    case_ids: tuple[str, ...]
    api: str | None = None
    endpoint: str | None = None
    cell: str | None = None


_DMAC_INVALID_S0_SHAPES = (("a", "dst"), ("b", "src"), ("c", "both"), ("d", "dst"))
# None means the endpoint must be non-null; it does not establish ownership.
# The ownership proof remains the producer's setup_mask and its source-owned
# allocation/module buffer contract.
_DMAC_INVALID_S0_POINTER_SHAPES = {
    "a": (None, 0),
    "b": (0, None),
    "c": (None, None),
    "d": (None, 0xFFFFFFFF),
}
_DMAC_INVALID_B_LAUNCHES = (
    ("dma-invalid-tail-memcpy-dst", "b1", "memcpy", "dst"),
    ("dma-invalid-tail-memcpy-src", "b2", "memcpy", "src"),
    ("dma-invalid-tail-try-dst", "b3", "try", "dst"),
    ("dma-invalid-tail-try-src", "b4", "try", "src"),
)
DMAC_INVALID_CASES = {
    "dma-invalid-tail-s0": DmacInvalidLaunch(
        tier="S",
        case_ids=tuple(
            f"invalid-tail-s0-{shape}-{api}"
            for api in ("memcpy", "try")
            for shape, _endpoint in _DMAC_INVALID_S0_SHAPES
        ),
    ),
    **{
        campaign_case: DmacInvalidLaunch(
            tier="B",
            case_ids=tuple(
                f"invalid-tail-{cell}-delta-{delta:04x}"
                for delta in DMAC_INVALID_DELTAS
            ),
            api=api,
            endpoint=endpoint,
            cell=cell,
        )
        for campaign_case, cell, api, endpoint in _DMAC_INVALID_B_LAUNCHES
    },
}

# Block allocated, page geometry, refused page at the block's end: the one boundary a cell
# can cross (bits 0-2; the begin-side refusal of the 2026-11-02 design is gone).
DMAC_INVALID_SETUP_MASK = 0x7

DMAC_INVALID_FIELDS = frozenset({
    "result", "rc", "P", "matches", "guards_outside", "post_guard",
    "overflow_band", "source_intact", "setup_mask", "K", "delta", "api",
    "endpoint", "cache_discipline", "tier", "executed", "payload_mutations",
    "source_addr", "destination_addr",
})


def _parse_dmac_invalid_values(record: TestResult, campaign_case: str) -> dict[str, int | str]:
    raw_values = dict(record.values)
    values = _io_fields(
        "PSP-DMAC-001", record, set(DMAC_INVALID_FIELDS), {"api", "endpoint", "tier"}
    )
    numeric_fields = DMAC_INVALID_FIELDS - {"api", "endpoint", "tier"}
    for field in numeric_fields:
        value = raw_values.get(field)
        if not isinstance(value, str) or not value.startswith("0x"):
            raise ProtocolError(f"{campaign_case}: {record.case_id} {field} is not hexadecimal")
    if values["result"] != values["rc"]:
        raise ProtocolError(f"{campaign_case}: {record.case_id} result does not match rc")
    if values["K"] != DMAC_INVALID_K:
        raise ProtocolError(f"{campaign_case}: {record.case_id} changed the disputed K boundary")
    if values["source_intact"] not in {0, 1} or values["cache_discipline"] not in {0, 1}:
        raise ProtocolError(f"{campaign_case}: {record.case_id} boolean field is outside 0/1")
    if values["executed"] not in {0, 1}:
        raise ProtocolError(f"{campaign_case}: {record.case_id} executed is outside 0/1")
    if any(not 0 <= _int_field(values, field) <= 0xFFFFFFFF for field in (
        "source_addr", "destination_addr",
    )):
        raise ProtocolError(
            f"{campaign_case}: {record.case_id} diagnostic address is not a PSP address"
        )
    return values


def parse_dmac_cells_output(text: str, *, require_complete: bool = True) -> SequenceReport:
    sequence = parse_sequence(text, DMAC_CELL_SPEC, require_complete=require_complete)
    _validate_scalar_shape(sequence, DMAC_CELL_OUT_COUNTS)
    for case_id, record in sequence.results.items():
        if case_id == DMAC_CELL_SPEC.terminal_case:
            continue
        values = {key: int(value, 0) for key, value in record.values}
        if case_id.startswith("align-"):
            _, api_name, side, offset_text = case_id.split("-")
            offset = int(offset_text, 16)
            expected_api = 0 if api_name == "memcpy" else 1
            src_offset = offset if side in {"src", "both"} else 0
            dst_offset = offset if side in {"dst", "both"} else 0
            wanted = {
                "out0": expected_api,
                "out1": src_offset,
                "out2": dst_offset,
                "out3": 64,
            }
            source_address, destination_address = values["out8"], values["out9"]
            if source_address % 16 != src_offset or destination_address % 16 != dst_offset:
                raise ProtocolError(f"PSP-DMAC-001: {case_id} address alignment is false")
            safe = values["out6"] == 0 and values["out7"] == 1
        else:
            _, api_name, direction, delta_text = case_id.split("-")
            delta = int(delta_text, 16)
            expected_api = 0 if api_name == "memcpy" else 1
            expected_direction = 0 if direction == "forward" else 1
            wanted = {
                "out0": expected_api,
                "out1": expected_direction,
                "out2": delta,
                "out3": 64,
            }
            source_address, destination_address = values["out8"], values["out9"]
            address_delta = (destination_address - source_address) & 0xFFFFFFFF
            wanted_delta = delta if expected_direction == 0 else (0x100000000 - delta)
            if address_delta != wanted_delta:
                raise ProtocolError(f"PSP-DMAC-001: {case_id} overlap direction is false")
            safe = values["out6"] == 0
        for field, expected in wanted.items():
            if values[field] != expected:
                raise ProtocolError(
                    f"PSP-DMAC-001: {case_id} {field}={values[field]:#x}, "
                    f"expected {expected:#x}"
                )
        if record.status == "PASS" and not safe:
            raise ProtocolError(f"PSP-DMAC-001: {case_id} PASS has a changed guard/source")
    return sequence


def parse_dmac_invalid_tail_output(text: str, campaign_case: str):
    launch = DMAC_INVALID_CASES.get(campaign_case)
    if launch is None:
        raise ProtocolError(f"unknown isolated DMAC invalid-tail case {campaign_case!r}")
    parsed = parse_output(text)
    if len(parsed.results) != len(launch.case_ids):
        raise ProtocolError(f"{campaign_case}: stream does not contain its complete cell set")
    observed_ids = tuple(record.case_id for record in parsed.results)
    if observed_ids != launch.case_ids:
        raise ProtocolError(f"{campaign_case}: cell ids or order differ from the launch contract")
    if any(record.test_id != "PSP-DMAC-001" for record in parsed.results):
        raise ProtocolError(f"{campaign_case}: stream contains a foreign test id")
    statuses = {record.status for record in parsed.results}
    if len(statuses) != 1 or not statuses <= {"PASS", "SKIP"}:
        raise ProtocolError(f"{campaign_case}: stream has a mixed or failing cell status")

    for record in parsed.results:
        values = _parse_dmac_invalid_values(record, campaign_case)
        if values["tier"] != launch.tier:
            raise ProtocolError(f"{campaign_case}: {record.case_id} has the wrong tier")
        if launch.tier == "S":
            shape, api = record.case_id.removeprefix("invalid-tail-s0-").rsplit("-", 1)
            endpoint = dict(_DMAC_INVALID_S0_SHAPES).get(shape)
            if endpoint is None or values["api"] != api or values["endpoint"] != endpoint:
                raise ProtocolError(f"{campaign_case}: {record.case_id} pointer cell is mislabeled")
            if values["delta"] != 0:
                raise ProtocolError(f"{campaign_case}: {record.case_id} size-zero cell has a delta")
        else:
            if values["api"] != launch.api or values["endpoint"] != launch.endpoint:
                raise ProtocolError(f"{campaign_case}: {record.case_id} API or endpoint is mislabeled")
            delta = int(record.case_id.rsplit("-", 1)[1], 16)
            if values["delta"] != delta or delta not in DMAC_INVALID_DELTAS:
                raise ProtocolError(f"{campaign_case}: {record.case_id} delta is outside the cell matrix")
        if record.status == "SKIP":
            if values["executed"] != 0 or values["setup_mask"] == DMAC_INVALID_SETUP_MASK:
                raise ProtocolError(f"{campaign_case}: {record.case_id} SKIP did not fail a setup gate")
            if values["cache_discipline"] != 0:
                raise ProtocolError(f"{campaign_case}: {record.case_id} SKIP claims a transfer cache bracket")
            if values["source_intact"] != 0:
                raise ProtocolError(
                    f"{campaign_case}: {record.case_id} SKIP cannot claim source integrity"
                )
            if any(values[field] != 0 for field in (
                "P", "matches", "guards_outside", "post_guard", "overflow_band",
                "payload_mutations",
            )):
                raise ProtocolError(f"{campaign_case}: {record.case_id} SKIP contains transfer mutations")
            continue

        if values["executed"] != 1 or values["setup_mask"] != DMAC_INVALID_SETUP_MASK:
            raise ProtocolError(f"{campaign_case}: {record.case_id} PASS lacks ownership proof")
        if values["cache_discipline"] != 1 or values["source_intact"] != 1:
            raise ProtocolError(f"{campaign_case}: {record.case_id} PASS lacks cache/source integrity")
        if values["guards_outside"] != 0:
            raise ProtocolError(f"{campaign_case}: {record.case_id} changed an outside guard")

        if launch.tier == "S":
            if values["P"] != 0 or values["matches"] != 0:
                raise ProtocolError(f"{campaign_case}: {record.case_id} size-zero cell moved bytes")
            if any(values[field] != 0 for field in (
                "post_guard", "overflow_band", "payload_mutations",
            )):
                raise ProtocolError(f"{campaign_case}: {record.case_id} size-zero cell mutated scratch")
            expected_source, expected_destination = _DMAC_INVALID_S0_POINTER_SHAPES[shape]
            for field, expected in (
                ("source_addr", expected_source),
                ("destination_addr", expected_destination),
            ):
                matches_shape = (
                    values[field] != 0 if expected is None else values[field] == expected
                )
                if not matches_shape:
                    raise ProtocolError(
                        f"{campaign_case}: {record.case_id} {field} does not match its S0 pointer shape"
                    )
            continue

        delta_text = record.case_id.rsplit("-", 1)[1]
        delta = int(delta_text, 16)
        requested = DMAC_INVALID_K + delta
        copied = _int_field(values, "P")
        matches = _int_field(values, "matches")
        if copied > requested or matches > requested or copied > matches:
            raise ProtocolError(f"{campaign_case}: {record.case_id} copy counts exceed the request")
        if launch.endpoint == "dst":
            if values["payload_mutations"] != 0:
                raise ProtocolError(
                    f"{campaign_case}: {record.case_id} destination cell claims source payload mutations"
                )
            post_guard = _int_field(values, "post_guard")
            overflow_band = _int_field(values, "overflow_band")
            if post_guard > DMAC_INVALID_POST_GUARD_BYTES or \
                    overflow_band > DMAC_INVALID_OVERFLOW_BAND_BYTES:
                raise ProtocolError(f"{campaign_case}: {record.case_id} mutation count exceeds its region")
            expected_overrun = max(copied - DMAC_INVALID_K, 0)
            expected_post = min(expected_overrun, DMAC_INVALID_POST_GUARD_BYTES)
            expected_band = max(expected_overrun - DMAC_INVALID_POST_GUARD_BYTES, 0)
            if post_guard != expected_post or overflow_band != expected_band:
                raise ProtocolError(f"{campaign_case}: {record.case_id} overrun classification is incomplete")
        elif any(_int_field(values, field) != 0 for field in (
            "post_guard", "overflow_band", "payload_mutations",
        )):
            raise ProtocolError(f"{campaign_case}: {record.case_id} source cell mutated its scratch block")
    return parsed


# ---------------------------------------------------------------------------
# PSP-KERNEL-002 zero-duration delay/yield/callback probe
# ---------------------------------------------------------------------------

DELAY_ZERO_SEMANTIC_CASES = ("delay-threadcb-zero", "delay-thread-zero")
DELAY_ZERO_SPEC = StreamSpec(
    test_id="PSP-KERNEL-002",
    semantic_cases=DELAY_ZERO_SEMANTIC_CASES,
    terminal_case="delay-zero-done",
)
DELAY_ZERO_OUT_COUNTS = {case_id: 10 for case_id in DELAY_ZERO_SEMANTIC_CASES}
DELAY_ZERO_OUT_COUNTS["delay-zero-done"] = 1


def parse_delay_zero_output(text: str, *, require_complete: bool = True) -> SequenceReport:
    sequence = parse_sequence(text, DELAY_ZERO_SPEC, require_complete=require_complete)
    _validate_scalar_shape(sequence, DELAY_ZERO_OUT_COUNTS)
    for case_id, record in sequence.results.items():
        if case_id == DELAY_ZERO_SPEC.terminal_case or record.status != "PASS":
            continue
        values = {key: int(value, 0) for key, value in record.values}
        if values["out0"] != 0 or values["out2"] != 0 or \
                values["out3"] != 0 or values["out6"] != values["out7"] or \
                values["out8"] != 2:
            raise ProtocolError(
                f"PSP-KERNEL-002: {case_id} PASS did not start with an equal-priority "
                "ready thread and pending callback"
            )
    return sequence


# ---------------------------------------------------------------------------
# Campaign cases whose measurements are intentionally still NOT_RUN.
# ---------------------------------------------------------------------------

CAMPAIGN_PROBE_CASES: dict[str, tuple[StreamSpec, dict[str, int]]] = {}


def _register_campaign_probe(
    campaign_case: str,
    test_id: str,
    semantic_cases: tuple[str, ...] | tuple[tuple[str, int], ...] | dict[str, int],
    out_counts: dict[str, int] | None = None,
    *,
    terminal_case: str | None = None,
    fail_optional_fields: dict[str, set[str] | frozenset[str]] | None = None,
) -> None:
    terminal = terminal_case or f"{campaign_case}-done"
    case_ids: tuple[str, ...]
    case_counts: dict[str, int]
    if out_counts is None:
        rows = tuple(semantic_cases.items()) if isinstance(semantic_cases, dict) else tuple(semantic_cases)
        if not all(
            isinstance(row, tuple) and len(row) == 2
            and isinstance(row[0], str) and isinstance(row[1], int)
            for row in rows
        ):
            raise ValueError(f"{campaign_case}: registration rows must be (case_id, out_count) pairs")
        pairs = cast("tuple[tuple[str, int], ...]", rows)
        terminal_rows = tuple(row for row in pairs if row[0] == terminal)
        if terminal_rows and (len(terminal_rows) != 1 or terminal_rows[0][1] != 1):
            raise ValueError(f"{campaign_case}: terminal registration row must have count one")
        semantic_rows = tuple(row for row in pairs if row[0] != terminal)
        case_ids = tuple(row[0] for row in semantic_rows)
        case_counts = dict(pairs)
        if len(case_counts) != len(pairs):
            raise ValueError(f"{campaign_case}: registration rows contain duplicate case IDs")
        case_counts.pop(terminal, None)
    else:
        case_ids = cast("tuple[str, ...]", tuple(semantic_cases))
        case_counts = out_counts
    if len(set(case_ids)) != len(case_ids):
        raise ValueError(f"{campaign_case}: semantic case list contains duplicates")
    if terminal in case_ids:
        raise ValueError(f"{campaign_case}: terminal case is also a semantic case")
    count_cases = set(case_counts)
    semantic_set = set(case_ids)
    if count_cases != semantic_set and not (
        terminal in count_cases and count_cases - {terminal} == semantic_set
    ):
        raise ValueError(f"{campaign_case}: out_counts keys must match semantic cases exactly")
    optional = fail_optional_fields or {}
    if set(optional) - set(case_ids):
        raise ValueError(f"{campaign_case}: failure-field exceptions name an unregistered case")
    for case_id, fields in optional.items():
        allowed_fields = {"result", *(f"out{i}" for i in range(case_counts[case_id]))}
        if set(fields) - allowed_fields:
            raise ValueError(f"{campaign_case}: failure-field exception names an absent field")
    spec = StreamSpec(
        test_id,
        case_ids,
        terminal,
        fail_optional_fields=tuple(
            (case_id, frozenset(fields)) for case_id, fields in sorted(optional.items())
        ),
    )
    counts = dict(case_counts)
    counts[spec.terminal_case] = 1
    CAMPAIGN_PROBE_CASES[campaign_case] = (spec, counts)


# probe_kernel_semantics.c cases 202 and 203 (#4050). A row whose free layout did not form is still a
# PASS record: it makes no request and leaves the request words at the sentinel.
_register_campaign_probe(
    "partition-frag", "PSP-KERNEL-PARTITION-002",
    {"pf-free-start": 2, "pf-low-fit": 11, "pf-low-aligned-skip": 10, "pf-high-fit": 11,
     "pf-high-aligned-skip": 11, "pf-free-end": 2},
)
_register_campaign_probe(
    "partition-high-frag", "PSP-KERNEL-PARTITION-003",
    {"pf3-free-start": 2, "pf3-layout": 8, "pf3-high-fit": 12, "pf3-high-aligned-skip": 8,
     "pf3-free-end": 2},
)
_register_campaign_probe(
    "kernel-alarm", "PSP-ALARM-001",
    {"alarm-null-handler": 2, "alarm-zero-clock": 3, "alarm-table-exhaustion": 3,
     "alarm-cancel-fired-once": 3, "alarm-cancel-cancelled": 3,
     "alarm-cancel-unknown": 1, "alarm-rearm-base": 5,
     "alarm-blocking-in-handler": 5},
)
_register_campaign_probe(
    "thread-scheduler", "PSP-THREAD-003",
    {"thread-suspend-idle": 4, "thread-suspend-self": 4,
     "thread-resume-idle": 1, "thread-rotate-range": 1,
     "thread-ready-order-after-rotate": 7, "thread-suspend-wait-timeout": 5},
)
_register_campaign_probe(
    "wait-outcomes", "PSP-WAIT-001",
    {case_id: 5 for case_id in (
        "sema-signal-before-deadline-late-dispatch",
        "event-signal-before-deadline-late-dispatch",
        "sema-cancel-before-deadline-late-dispatch",
        "event-cancel-before-deadline-late-dispatch",
    )},
)
_register_campaign_probe(
    "refer-status-size", "PSP-KERNEL-STATUS-001",
    {f"{kind}-size-{size}": 5
     for kind in ("sema", "event", "mbx")
     for size in ("zero", "8", "40", "full")},
)
_register_campaign_probe(
    "ge-break-continue", "PSP-GE-CONTROL-001",
    {"ge-break-no-active-list": 2, "ge-continue-no-paused-list": 1,
     "ge-break-invalid-mode": 2, "ge-list-sync-paused": 3,
     "ge-draw-sync-paused": 3, "ge-continue-drain": 5,
     "ge-quiesce-after-continue": 4, "ge-break-reset-no-dequeue": 2,
     "ge-list-sync-cancelled": 3, "ge-draw-sync-cancelled": 3,
     "ge-quiesce-after-cancel": 4, "ge-list-dequeue-stalled": 4,
     "ge-quiesce-after-dequeue": 4},
)
# ge-sync-ids (78, probe.c, #1374): GE sync results for a queue id no enqueue returned, the id
# of a completed list (before and after later lists, and after a sceGeDrawSync(0)) and a list
# a reset removed, in the poll form and in the bounded blocking form, and sync types other
# than 0 and 1 on an idle GE. A blocking record is qid, returned (0: no return within the
# 200 ms bound), result, wait result, delete result and elapsed us.
GE_SYNC_IDS_OUT_COUNTS = {
    "ge-list-sync-unknown-poll": 4, "ge-list-dequeue-unknown": 2,
    "ge-list-sync-completed-poll": 7, "ge-sync-invalid-mode": 4,
    "ge-list-sync-after-reenqueue": 7, "ge-list-sync-stale-1": 7, "ge-list-sync-stale-2": 7,
    "ge-list-sync-stale-3": 7, "ge-draw-sync-idle-wait": 6, "ge-list-sync-after-draw-wait": 4,
    "ge-list-sync-cancelled-poll": 4, "ge-draw-sync-after-reset-wait": 6,
    "ge-list-sync-completed-wait": 6, "ge-list-sync-cancelled-wait": 6,
    "ge-list-sync-unknown-wait": 6, "ge-list-sync-stale-wait": 6, "ge-sync-quiesce": 4,
}
_register_campaign_probe(
    "ge-sync-ids", "PSP-GE-SYNC-001", GE_SYNC_IDS_OUT_COUNTS,
)
# ge-signal (181, probe.c): GE SIGNAL handler behaviours and RJUMP/RCALL offset alignment.
# Every record is emitted on every run, so the stream is fixed-shape: a setup record, three
# records per cell in the order the probe runs them (-cb the handler calls, -run the first
# 100 ms of list states and the markers, -end the bounded continue, the second 100 ms, the
# reset and the final markers) and a teardown record. Format and completion only.
GE_SIGNAL_CELLS = (
    "ctl", "b01", "b02", "b03", "b01-nocb", "b02-nocb", "b03-nocb", "b02-block", "b00", "b04",
    "rjump-al", "rcall-al", "rjump-un", "rcall-un",
)
GE_SIGNAL_PARTS = (("cb", 24), ("run", 19), ("end", 27))
GE_SIGNAL_ROWS = (
    (("gsg-setup", 7),)
    + tuple((f"gsg-{cell}-{part}", count) for cell in GE_SIGNAL_CELLS
            for part, count in GE_SIGNAL_PARTS)
    + (("gsg-teardown", 12),)
)
GE_SIGNAL_CASES = tuple(case for case, _count in GE_SIGNAL_ROWS)
_register_campaign_probe(
    "ge-signal", "PSP-GE-SIGNAL-001", GE_SIGNAL_ROWS,
)
# ge-signal-handlers (296, probe.c): #2397, the same three records per cell and a fourth, -act.
GE_SIGNAL_HANDLER_CELLS = (
    "ctl", "b01", "b02", "b03", "b01-nocb", "b02-nocb", "b03-nocb", "b02-block", "rjump-al", "rcall-al",
    "two-b01", "two-b02", "mask-ctl", "mask-b01", "mask-b02", "in-stall", "in-enq", "in-head", "in-deq",
    "in-cont", "in-cont-b03", "b01-e2", "b03-e0", "b03-e1", "b03-e3", "b08", "old-ctl", "old-b01", "old-b02",
    "old-b03", "old-b01-nocb", "old-b03-e0", "old-b01-e1", "old-b01-e2", "old-b01-e3", "old-b01-e4", "b00",
    "b04",
)
_register_campaign_probe(
    "ge-signal-handlers", "PSP-GE-SIGNAL-002",
    (("gsg-setup", 9),)
    + tuple((f"gsg-{cell}-{part}", count) for cell in GE_SIGNAL_HANDLER_CELLS
            for part, count in (*GE_SIGNAL_PARTS, ("act", 16)))
    + (("gsg-teardown", 12),),
)
_register_campaign_probe(
    "kernel-misc", "PSP-KERNEL-MISC-001",
    {"sysclock-wide": 4, "ctrl-sampling-mode": 2, "thread-profiler": 2,
     "global-profiler": 2, "vtimer-basic": 13, "display-basic": 4,
     "impose-basic": 5},
)
_register_campaign_probe(
    "sysclock-null", "PSP-KERNEL-SYSCLOCK-001",
    {cell: 4 for cell in (
        "ptr-1234567890", "ptr-2pow32", "ptr-hibit", "ptr-allones", "wide-2pow32", "wide-hibit",
        "wide-allones", "ptr-alias", "ptr-null-usec", "ptr-null-sec", "wide-null-usec", "wide-null-sec")},
)
# sysclock-more and sysclock-risk: the same two calls with a NULL output over more clocks (#3429).
# sysclock-risk hung the PSP at ptr-both-null, so its stream has never been complete.
_register_campaign_probe(
    "sysclock-more", "PSP-KERNEL-SYSCLOCK-002",
    {f"{form}-{null}-{clock}": 4
     for null, clocks in (("nsec", ("0", "1", "999999", "1000000", "ffffffff")),
                          ("nusec", ("0", "1", "999999", "1000000", "ffffffff", "2pow32", "hibit",
                                     "allones")))
     for form in ("ptr", "wide") for clock in clocks},
)
_register_campaign_probe(
    "sysclock-risk", "PSP-KERNEL-SYSCLOCK-002",
    {cell: 4 for cell in (
        "ptr-nsec-2pow32", "wide-nsec-2pow32", "ptr-nsec-hibit", "wide-nsec-hibit", "ptr-nsec-allones",
        "wide-nsec-allones", "ptr-both-null", "wide-both-null", "ptr-null-clock")},
)
_register_campaign_probe(
    "ms-free", "PSP-MS-FREE-001",
    {"ms0-2425818": 9, "fatms0-2425818": 9, "mscmhc0-2025806": 1},
)
# vfpu-compare: 15 operand pairs for each of vscmp.s, vsge.s and vslt.s, emitted
# op-major (every vscmp.s cell, then vsge.s, then vslt.s), each with three
# words: the model word, then the two operands. PASS means the compare wrote its
# destination; agreement with the model is the result word against out0, which a
# report reads (the status does not judge it). The parser checks shape.
_VFPU_COMPARE_PAIRS = (
    "lt", "eq", "gt", "zero-pos-neg", "zero-neg-pos", "nan-left-quiet",
    "nan-right-quiet", "nan-left-signal", "nan-right-signal", "nan-left-negative",
    "inf-pos-neg", "inf-neg-pos", "inf-pos-pos", "inf-neg-neg", "inf-pos-finite",
)
_register_campaign_probe(
    "vfpu-compare", "PSP-VFPU-CMP-001",
    {f"{op}-{pair}": 3 for op in ("vscmp", "vsge", "vslt") for pair in _VFPU_COMPARE_PAIRS},
)


# HLE measurement families (probe_hle_measure.c; H-oracle-hle-measure-1009).
# Every cell is emitted, as PASS, FAIL or SKIP, so each stream has a fixed shape
# and order. The contracts check shape and order only: no PSP return value is
# asserted, because these probes exist to measure what the console returns. The
# exceptions are validate_hle_edram_restore, which checks the GE probe's own restore
# of the state it changed, and validate_hle_savedata_getsize_absent, which checks the
# precondition that probe measures under; neither is a console semantic.
_register_campaign_probe(
    "hle-kernel-status", "PSP-HLE-KERNEL-STATUS-001",
    {"sys-status-size-0x1c": 8, "sys-status-size-0x20": 8,
     "sys-status-size-0x08": 8, "sys-status-size-0x00": 8,
     "fpl-create": 1, "fpl-refer-full-all-free": 14,
     "fpl-try-alloc-a": 1, "fpl-try-alloc-b": 1, "fpl-try-alloc-exhausted": 1,
     "fpl-refer-full-two-held": 14, "fpl-refer-size-0x08-two-held": 14,
     "fpl-refer-size-0x00-two-held": 14, "fpl-free-a": 1,
     "fpl-refer-full-one-free": 14, "fpl-free-b": 1, "fpl-delete": 1,
     "fpl-refer-full-after-delete": 14},
)
_register_campaign_probe(
    "hle-vtimer", "PSP-HLE-VTIMER-001",
    {"vtimer-create": 1, "vtimer-refer-created": 18, "vtimer-stop-not-started": 1,
     "vtimer-start": 1, "vtimer-time-running-early": 2,
     "vtimer-refer-running-early": 18, "vtimer-delay-20ms": 1,
     "vtimer-time-running-20ms": 2, "vtimer-stop": 1, "vtimer-time-stopped": 2,
     "vtimer-refer-stopped": 18, "vtimer-delay-20ms-stopped": 1,
     "vtimer-time-stopped-later": 2, "vtimer-start-restart": 1,
     "vtimer-refer-size-0x08": 18, "vtimer-delete-running": 1,
     "vtimer-refer-after-delete": 18, "vtimer-delete-again": 1},
)
# hle-power-clock: the scePower getters return the clock, so for the Int and bare
# getters the record's result IS the value (the frequency) and out0 repeats it. For
# the Float getters result is the IEEE-754 bit pattern and out0 the truncated integer
# part (all ones when out of range or NaN). The contract checks field shape only, so
# result is never read here as a return code.
_register_campaign_probe(
    "hle-power-clock", "PSP-HLE-POWER-001",
    {case_id: 1 for case_id in (
        "pll-clock-int", "pll-clock-float", "cpu-clock-int", "cpu-clock-float",
        "cpu-clock-alias", "bus-clock-int", "bus-clock-float", "bus-clock-alias",
        "cpu-clock-int-repeat",
    )},
)
_register_campaign_probe(
    "hle-hprm", "PSP-HLE-HPRM-001",
    {case_id: 1 for case_id in (
        "hprm-remote-first", "hprm-headphone-first", "hprm-microphone-first",
        "hprm-remote-second", "hprm-headphone-second", "hprm-microphone-second",
    )},
)
# hle-hprm-keys (213, probe_hle_measure.c): #5678's calls that SDL and other PSPDEV libraries make.
_register_campaign_probe(
    "hle-hprm-keys", "PSP-HLE-HPRM-002",
    {"hk-exist": 3, "hk-key-0": 3, "hk-peek-latch-0": 6, "hk-read-latch-0": 6, "hk-read-latch-1": 6,
     "hk-key-1": 3, "hk-peek-latch-1": 6, "hk-read-latch-2": 6, "hk-peek-latch-2": 6,
     "hk-power-tick": 4, "hk-random-seed-0": 8, "hk-random-seed-5489": 8, "hk-random-seed-max": 8,
     **{f"hk-matrix-{kind}": 5 for kind in range(13)}},
)
_register_campaign_probe(
    "hle-ctrl-latch", "PSP-HLE-CTRL-LATCH-001",
    {"latch-read-initial": 4, "latch-peek-initial": 4, "latch-poll-window": 6,
     "latch-read-after-poll": 4, "latch-peek-after-poll": 4,
     "latch-read-clears-peek-keeps": 5},
)
_register_campaign_probe(
    "hle-sysparam", "PSP-HLE-SYSPARAM-001",
    {**{f"int-id-{i}": 1 for i in range(2, 10)},
     "int-unknown-0": 1, "int-unknown-10": 1, "int-unknown-64": 1,
     "string-id-1-len-0x80": 3, "string-id-1-len-0x04": 3},
)
_register_campaign_probe(
    "hle-ge-edram", "PSP-HLE-GE-EDRAM-001",
    {case_id: 1 for case_id in (
        "edram-size", "edram-addr", "edram-width-query-initial",
        "edram-width-set-512", "edram-width-set-1024", "edram-width-set-2048",
        "edram-width-set-4096", "edram-width-restore", "edram-width-query-final",
    )},
)

# Single-launch HLE cases (probe_hle_measure.c, one launch each). Shape only: a cell
# is PASS when its calls completed, SKIP when the object it needs was not obtained,
# and every out word is an observation. Nothing here compares a value with a PSP
# expectation. The fixed-pool delete cells of hle-kernel-pool-bounds are PASS with
# out0 0 when their create was refused (validate_hle_pool_bounds_deletes).
_register_campaign_probe(
    "hle-vtimer-unit", "PSP-HLE-VTIMER-002",
    {"vtimer-unit-create": 1, "vtimer-unit-start": 1, "vtimer-unit-time-a": 2,
     "vtimer-unit-systime-a": 2, "vtimer-unit-delay": 1, "vtimer-unit-time-b": 2,
     "vtimer-unit-systime-b": 2, "vtimer-unit-base-running": 2,
     "vtimer-unit-refer-running": 2, "vtimer-unit-stop": 1,
     "vtimer-unit-base-stopped": 2, "vtimer-unit-refer-stopped": 2,
     "vtimer-unit-delete": 1},
)
_register_campaign_probe(
    "hle-vtimer-errors", "PSP-HLE-VTIMER-003",
    {"vtimer-err-create-stale": 1, "vtimer-err-delete-stale": 1,
     "vtimer-err-start-deleted": 1, "vtimer-err-stop-deleted": 1,
     "vtimer-err-time-deleted": 2, "vtimer-err-cleanup-stale": 0,
     "vtimer-err-create-live": 1, "vtimer-err-delete-live": 1,
     "vtimer-err-noslot-create": 2, "vtimer-err-noslot-cleanup": 2},
)
_register_campaign_probe(
    "hle-kernel-pool-bounds", "PSP-HLE-KERNEL-STATUS-002",
    {"fpl-create-size-0x00": 1, "fpl-delete-size-0x00": 1,
     "fpl-create-size-0x7fffffff": 1, "fpl-delete-size-0x7fffffff": 1,
     "vpl-create": 1, "vpl-try-alloc-refusal": 2, "vpl-free-all": 2,
     "vpl-delete": 1},
)
_register_campaign_probe(
    "hle-null-out-pointers", "PSP-HLE-NULL-OUT-001",
    {"null-vtimer-create": 0, "null-sys-status": 0, "null-vtimer-time": 0,
     "null-vtimer-base": 0, "null-vtimer-refer": 0, "null-vtimer-delete": 0},
)
_register_campaign_probe(
    "hle-power-float-v0", "PSP-HLE-POWER-002",
    {"pll-clock-float-v0": 1, "cpu-clock-float-v0": 1, "bus-clock-float-v0": 1},
)
_HLE_AUDIO_SRC_INVALID_CASES = (
    "src-reserve-invalid-samples-zero", "src-reserve-invalid-samples-65",
    "src-reserve-invalid-samples-4096", "src-reserve-invalid-frequency",
    "src-reserve-invalid-channels-1", "src-reserve-invalid-channels-4",
)
_register_campaign_probe(
    "hle-audio-src", "PSP-HLE-AUDIO-SRC-001", {
        "src-release-unreserved": 0, "src-output-unreserved": 2,
        "src-reserve-valid": 3, "src-reserve-already-held": 3,
        "src-output-blocking-0": 2, "src-release-after-output": 0,
        "src-release-again": 0,
        **{case_id: 4 for case_id in _HLE_AUDIO_SRC_INVALID_CASES},
        "out2-then-src-reserve": 3, "src-then-out2-reserve": 3,
        "src-final-cleanup": 0, "out2-final-cleanup": 0,
    },
)
# hle-savedata-getsize (#308): each dialog cell carries InitStart's return as its result and 24
# words (eight driver words, the bind word and the 15 sizeInfo words); each save-absent cell
# carries sceIoGetstat's return and st_mode; volatile-lock-before carries TryLock's return, the
# Unlock return and the size. Every word is an observation, except that each save-absent
# result must say the save is absent (validate_hle_savedata_getsize_absent).
_HLE_SAVEDATA_GETSIZE_DIALOG_CASES = (
    "getsize-missing-secure", "getsize-missing-empty", "getsize-missing-shortfall",
    "getsize-missing-null",
)
_HLE_SAVEDATA_GETSIZE_ABSENT_CASES = (
    "save-absent-before", "save-absent-after-secure", "save-absent-after-empty",
    "save-absent-after-shortfall", "save-absent-after-null",
)
_register_campaign_probe(
    "hle-savedata-getsize", "PSP-HLE-SAVEDATA-GETSIZE-001",
    ("save-absent-before", "volatile-lock-before", "getsize-missing-secure",
     "save-absent-after-secure", "getsize-missing-empty", "save-absent-after-empty",
     "getsize-missing-shortfall", "save-absent-after-shortfall",
     "getsize-missing-null", "save-absent-after-null"),
    {
        **{case_id: 24 for case_id in _HLE_SAVEDATA_GETSIZE_DIALOG_CASES},
        **{case_id: 1 for case_id in _HLE_SAVEDATA_GETSIZE_ABSENT_CASES},
        "volatile-lock-before": 2,
    },
)
# hle-io-trunc (#1892): what PSP_O_TRUNC shows through the same and a second descriptor on the
# Memory Stick. Every word is an observation (see probe_hle_measure.c for each cell's layout).
_register_campaign_probe(
    "hle-io-trunc", "PSP-HLE-IO-TRUNC-001",
    {
        "trunc-open-view": 7, "trunc-seek-read": 3, "trunc-seek-write": 11,
        "trunc-close-nowrite": 11, "trunc-recover-after-close": 10, "two-fd-view": 17,
        "two-fd-writer-survives": 16, "two-fd-trunc-writes-last": 13, "remove-absent": 2,
    },
)
# hle-savedata-nodata (180, probe_hle_measure.c): savedata modes on a save that does not exist
# (nodir), a save directory without PARAM.SFO (nosfo) and a probe-made save (data), then LOAD
# and DELETE of the missing save last. Each dialog cell carries InitStart's return and 11
# driver words plus its mode's output words; a cell skipped by the precheck or after a TIMEOUT
# keeps its word count. Every word is an observation; no PSP value is asserted.
HLE_SAVEDATA_NODATA_ROWS = (
    ("nodata-precheck", 4),
    ("nodir-autoload", 15), ("nodir-sizes", 24), ("nodir-list", 22), ("nodir-files", 24),
    ("nodir-readsecure", 15), ("nodir-read", 15), ("nodir-erasesecure", 13),
    ("nodir-erase", 13), ("nodir-deletedata", 13), ("nodir-autodelete", 13),
    ("nodir-getsize", 19),
    ("nosfo-setup", 5),
    ("nosfo-autoload", 15), ("nosfo-sizes", 24), ("nosfo-list", 22), ("nosfo-files", 24),
    ("nosfo-readsecure", 15), ("nosfo-read", 15), ("nosfo-erase", 13),
    ("nosfo-deletedata", 13), ("nosfo-autodelete", 13),
    ("nosfo-cleanup", 3),
    ("data-autosave", 14), ("data-autoload", 15), ("data-sizes", 24), ("data-list", 22),
    ("data-files", 24), ("data-readsecure", 15), ("data-erase-missing", 13),
    ("data-autodelete", 13),
    ("data-cleanup", 8),
    ("nodir-load", 15), ("nodir-delete", 13),
)
_register_campaign_probe(
    "hle-savedata-nodata", "PSP-HLE-SAVEDATA-NODATA-001", HLE_SAVEDATA_NODATA_ROWS,
)
_register_campaign_probe(
    "hle-timer-order", "PSP-HLE-TIMER-ORDER-001", {
        "alarm-same-delay-set": 1, "alarm-same-delay-a": 2,
        "alarm-same-delay-b": 2, "alarm-long-then-short-set": 1,
        "alarm-long-event": 2, "alarm-short-event": 2,
        "timer-order-vtimer-create": 1, "timer-order-vtimer-handler": 1,
        "timer-order-vtimer-alarm-set": 1, "timer-order-vtimer-event": 2,
        "timer-order-vtimer-alarm-event": 2, "alarm-zero-set": 1,
        "alarm-zero-event": 2, "alarm-same-delay-cleanup": 2,
        "alarm-long-short-cleanup": 2, "timer-order-vtimer-cleanup": 3,
        "alarm-zero-cleanup": 1,
    },
)

# hle-issues-batch (106, probe_hle_issues.c): the #356 model getters, then two passes of the
# #326 vscmp cells and the vrndi.s carry grids. Every row is emitted on every run, so the
# stream is fixed-shape; the row names are those of the 2026-10-24 measured build.
HLE_ISSUES_MODEL_CASES = (
    "model-ku-get-model", "model-sce-get-model", "model-ku-get-model-again",
    "model-sce-get-model-again", "model-kernel-get-model-07c586a1",
    "model-kernel-get-model-6373995d",
)
HLE_ISSUES_VSCMP_SETS = ("qnan-inf", "nan-kinds", "inf-inf", "zero-nan", "denorm-finite",
                         "nan-mixed")
HLE_ISSUES_VSCMP_FORMS = ("vscmp.s", "vscmp.p", "vscmp.t", "vscmp.q", "vscmp.q-same")
#: Carry-grid dimensions: 8 C2 words x 8 C3 words x 7 carry words, per stem and pass.
HLE_ISSUES_CARRY_GRID = (8, 8, 7)
HLE_ISSUES_CARRY_STEMS = ("rcar", "rcbig")
HLE_ISSUES_PASSES = 2


def _hle_issues_pass_cases(pass_index: int) -> tuple[str, ...]:
    vscmp = tuple(f"vscmp-p{pass_index}-{name}-{form}"
                  for name in HLE_ISSUES_VSCMP_SETS for form in HLE_ISSUES_VSCMP_FORMS)
    c2s, c3s, carries = HLE_ISSUES_CARRY_GRID
    carry = tuple(f"{stem}-p{pass_index}-{i}-{j}-{k}"
                  for stem in HLE_ISSUES_CARRY_STEMS
                  for i in range(c2s) for j in range(c3s) for k in range(carries))
    return vscmp + carry


HLE_ISSUES_BATCH_CASES = HLE_ISSUES_MODEL_CASES + tuple(
    case for pass_index in range(HLE_ISSUES_PASSES)
    for case in _hle_issues_pass_cases(pass_index))
_register_campaign_probe(
    "hle-issues-batch", "PSP-HLE-ISSUES-001", {
        **{case: 3 for case in HLE_ISSUES_MODEL_CASES},
        **{case: (16 if case.startswith("vscmp-") else 17)
           for case in HLE_ISSUES_BATCH_CASES if case not in HLE_ISSUES_MODEL_CASES},
    },
)

# vfpu-forms (108, probe_hle_issues.c): the #326 VFPU form words, two passes. Every row is
# emitted on every run, so the stream is fixed-shape: vh2f.s over 12 half pairs and vh2f.p
# over 6 (each under no S prefix and the two TN_PFX forms) plus the in-place vh2f.p, vuc2i.s
# over 10 byte words, vsocp.s over 22 operands and vsocp.p over 11 pairs, vwbn.s over 28
# operands at eight exponents and once more at 0x7f under P1, and 17 vrndf1.s/vrndf2.s draws.
VFPU_FORMS_PREFIXES = ("none", "p1", "p2")
VFPU_FORMS_WBN_FORMS = ("00", "01", "7e", "7f", "80", "96", "fe", "ff", "7f-p1")
VFPU_FORMS_GRID = {"h2f-s": 12, "h2f-p": 6, "uc2i": 10, "socp-s": 22, "socp-p": 11,
                   "wbn": 28, "rndf": 17}
VFPU_FORMS_PASSES = 2


def _vfpu_forms_pass_cases(p: int) -> tuple[str, ...]:
    g, pf = VFPU_FORMS_GRID, VFPU_FORMS_PREFIXES
    h2f = tuple(f"h2f-p{p}-s-{i}-{x}" for i in range(g["h2f-s"]) for x in pf)
    h2f += tuple(case for i in range(g["h2f-p"])
                 for case in (*(f"h2f-p{p}-p-{i}-{x}" for x in pf), f"h2f-p{p}-alias-{i}"))
    uc2i = tuple(f"uc2i-p{p}-{i}-{x}" for i in range(g["uc2i"]) for x in pf)
    socp = tuple(f"socp-p{p}-s-{i}-{x}" for i in range(g["socp-s"]) for x in pf)
    socp += tuple(f"socp-p{p}-p-{i}-{x}" for i in range(g["socp-p"]) for x in pf)
    wbn = tuple(f"wbn-p{p}-{form}-{i}" for form in VFPU_FORMS_WBN_FORMS for i in range(g["wbn"]))
    rndf = tuple(f"rndf{n}-p{p}-{k}" for n in (1, 2) for k in range(g["rndf"]))
    return h2f + uc2i + socp + wbn + rndf


VFPU_FORMS_CASES = tuple(case for p in range(VFPU_FORMS_PASSES)
                         for case in _vfpu_forms_pass_cases(p))
_register_campaign_probe(
    "vfpu-forms", "PSP-VFPU-FORMS-001", {case: (17 if case.startswith("rndf") else 13) for case in VFPU_FORMS_CASES},
)

# vfpu-funnel (118, probe_hle_issues.c): the #326 funnel add and average words, two passes.
# Every row is emitted on every run, so the stream is fixed-shape: per pass, vfad then vavg,
# each at .p, .t and .q (one step per form and size), over 26 operand sets, each under no S
# prefix and the two TN_PFX forms. Rows are <form>-p<pass>-<size>-<i>-<prefix>, 13 words each.
VFPU_FUNNEL_FORMS = ("fad", "avg")
VFPU_FUNNEL_SIZES = ("p", "t", "q")
VFPU_FUNNEL_PREFIXES = ("none", "p1", "p2")
VFPU_FUNNEL_OPERAND_SETS = 26
VFPU_FUNNEL_PASSES = 2
VFPU_FUNNEL_CASES = tuple(
    f"{form}-p{p}-{size}-{i}-{pfx}"
    for p in range(VFPU_FUNNEL_PASSES)
    for form in VFPU_FUNNEL_FORMS
    for size in VFPU_FUNNEL_SIZES
    for i in range(VFPU_FUNNEL_OPERAND_SETS)
    for pfx in VFPU_FUNNEL_PREFIXES
)
_register_campaign_probe(
    "vfpu-funnel", "PSP-VFPU-FUNNEL-001", {case: 13 for case in VFPU_FUNNEL_CASES},
)

# vfpu-sort (120, probe_hle_issues.c): the #326 vsrt1.q to vsrt4.q words, two passes. Every
# row is emitted on every run, so the stream is fixed-shape: per pass, the four forms (one
# step each) over 24 operand sets, each under no S prefix and the two TN_PFX forms. Rows are
# <form>-p<pass>-<i>-<prefix>, 13 words each.
VFPU_SORT_FORMS = ("srt1", "srt2", "srt3", "srt4")
VFPU_SORT_PREFIXES = ("none", "p1", "p2")
VFPU_SORT_OPERAND_SETS = 24
VFPU_SORT_PASSES = 2
VFPU_SORT_CASES = tuple(
    f"{form}-p{p}-{i}-{pfx}"
    for p in range(VFPU_SORT_PASSES)
    for form in VFPU_SORT_FORMS
    for i in range(VFPU_SORT_OPERAND_SETS)
    for pfx in VFPU_SORT_PREFIXES
)
_register_campaign_probe(
    "vfpu-sort", "PSP-VFPU-SORT-001", {case: 13 for case in VFPU_SORT_CASES},
)

# kernel-semantics (127, probe_kernel_semantics.c): the v0.0.2 kernel cells (#1287, #1390, #1383,
# #1380, #1382). Every row is emitted on every run with a fixed word count; a word that does
# not apply is 0xA5A5A5A5, and the io rows are SKIP when the probe-owned Memory Stick
# directory already existed. The parser checks the stream's shape, never a PSP value.
KERNEL_SEM_ROWS = {
    "subintr-register": 8, "subintr-order": 24, "subintr-times": 24, "subintr-release": 8,
    "ctrl-empty-read": 6, "ctrl-short-read-peek": 8, "ctrl-short-read": 3,
    "ctrl-short-read-next": 3, "ctrl-peek-count": 3, "ctrl-mode-digital": 9,
    "ctrl-mode-analog": 9, "ctrl-mode-digital-again": 9, "ctrl-cycle-5555": 13, "ctrl-cycle-wait": 3,
    "vmem-trylock-type-1": 4, "vmem-trylock-type-2": 4, "vmem-trylock-type-m1": 4,
    "vmem-lock-type-1": 4, "vmem-alloc-free": 6, "vmem-alloc-held": 6, "vmem-unlock": 1,
    "io-missing-parent": 4, "io-mkdir": 1, "io-excl-new": 3, "io-excl-existing": 5,
    "io-seek64": 16, "io-seek64-rdwr": 4, "io-cleanup": 3, "wlan-state": 2,
}
_register_campaign_probe(
    "kernel-semantics", "PSP-KERNEL-SEM-001", KERNEL_SEM_ROWS,
)

# io-seek-eof (136, probe_kernel_semantics.c): #1380 in the probe-owned ms0:/NKKSEM01: opens
# of a missing file without PSP_O_CREAT, negative seeks on read-write and read-only
# descriptors, a write after a seek past the end (size, gap bytes, tail) and a read past it.
# Every row is emitted on every run with a fixed word count (SKIP rows keep the shape).
IO_SEEK_EOF_ROWS = (
    ("io-eof-mkdir", 1), ("io-eof-missing", 5), ("io-eof-create", 3),
    ("io-eof-seek-negative", 16), ("io-eof-seek-negative-rdonly", 5),
    ("io-eof-write-past", 8), ("io-eof-gap", 8), ("io-eof-read-past", 5),
    ("io-eof-cleanup", 3),
)
_register_campaign_probe(
    "io-seek-eof", "PSP-IO-EOF-001", IO_SEEK_EOF_ROWS,
)

# hle-utility-none (140, probe_hle_measure.c): #1386 at status NONE, with no InitStart
# imported: for savedata, the message dialog, netconf, gamedata install and game sharing,
# GetStatus, Update(1), GetStatus, ShutdownStart, GetStatus, ShutdownStart, GetStatus.
HLE_UTILITY_NONE_ROWS = (
    ("utility-none-savedata", 7), ("utility-none-msgdialog", 7), ("utility-none-netconf", 7),
    ("utility-none-gamedata", 7), ("utility-none-sharing", 7),
)
_register_campaign_probe(
    "hle-utility-none", "PSP-HLE-UTILITY-NONE-001", HLE_UTILITY_NONE_ROWS,
)

# hle-std-handles (156, probe_hle_measure.c): #341's three standard handles, a one-byte write
# to Stdout and to Stderr, and a write to Stdout after closing it (the Stdin read is not run).
HLE_STD_HANDLES_ROWS = (
    ("stdio-handles", 3), ("stdio-write-stdout", 2), ("stdio-write-stderr", 2),
    ("stdio-close-stdout", 3),
)
_register_campaign_probe(
    "hle-std-handles", "PSP-HLE-STDIO-001", HLE_STD_HANDLES_ROWS,
)

# hle-self-stop-unload (167, probe_hle_measure.c): #341's sceKernelSelfStopUnloadModule from a helper
# PRX's own thread (the helper is case 172, hle-self-stop-helper, loaded from host0). Per form a
# 12-word record and a 3-word cleanup record; the form that may fault the launch runs last.
HLE_SELF_STOP_FORMS = ("arg0", "arg1", "argp-past-ram")
HLE_SELF_STOP_ROWS = tuple(
    row
    for form in HLE_SELF_STOP_FORMS
    for row in ((f"self-stop-{form}", 12), (f"self-stop-{form}-cleanup", 3))
)
_register_campaign_probe(
    "hle-self-stop-unload", "PSP-HLE-SELFSTOP-001", HLE_SELF_STOP_ROWS,
)

# hle-module-nostart (196, probe_hle_measure.c): #3939's start, stop, unload and reload of modules
# that declare no start routine, loaded from host0 (the helpers are cases 197-199, built from
# probe_hle_nostart_helper.c). Every record is PASS with its raw words; an unwritten word is the
# preset sentinel.
HLE_MODULE_NOSTART_ROWS = (
    ("nostart-load-query", 11), ("nostart-start", 3), ("nostart-unload-started", 3),
    ("nostart-unload-started-stop", 4), ("nostart-stop-unload", 7), ("nostart-stop-loaded", 5),
    ("nostart-start-twice", 7), ("nostart-reload-loaded", 6), ("nostart-reload-started", 10),
    ("nostart-reload-after-unload", 11), ("nostart-lib-load-start", 14),
    ("nostart-lib-reload-started", 3), ("nostart-lib-unload-started", 6),
    ("stoponly-load-query", 11), ("stoponly-unload-started", 7),
    ("stoponly-unload-started-stop", 7), ("stoponly-stop-unload", 9), ("nostart-cleanup", 9),
)
_register_campaign_probe(
    "hle-module-nostart", "PSP-HLE-MODULE-NOSTART-001", HLE_MODULE_NOSTART_ROWS,
)

# #6094's calls a tennis game makes and no PSP had answered for (probe_kernel_semantics.c). 240: threads, the
# exit callback, the data cache and the libc clocks. 241 and 243: the module manager on a module of our own
# (case 242, probe_hle_nostart_helper.c, loaded from host0). Every record is PASS with its raw words, or SKIP
# when the thread, callback or module it needs was not made; a word nobody wrote is the preset sentinel.
HLE_THREAD_TIME_ROWS = (
    ("tt-priority-main", 28), ("tt-priority-thread", 6), ("tt-wait-never-started", 2),
    ("tt-wait-ended-0x77", 5), ("tt-wait-ended-minus-17", 5), ("tt-wait-ended-0", 5),
    ("tt-wait-gone", 2), ("tt-wait-self", 2), ("tt-wait-uid-0", 2), ("tt-wait-uid-minus-1", 2),
    ("tt-wait-uid-sema", 2), ("tt-wait-running", 2), ("tt-wait-running-negative", 2),
    ("tt-wait-exit-delete", 2), ("tt-wait-timeout-10ms", 2), ("tt-wait-timeout-0", 2),
    ("tt-wait-timeout-1", 2), ("tt-wait-timeout-200", 2), ("tt-wait-wakeup", 22),
    ("tt-wait-release", 22), ("tt-wait-terminate", 22), ("tt-wait-terminate-delete", 22),
    ("tt-wait-suspend", 30), ("tt-wait-delete-refused", 22), ("tt-wait-three-waiters", 14),
    ("tt-cb-one", 17), ("tt-cb-two", 17), ("tt-cb-plain-wait", 17), ("tt-cb-pending", 17),
    ("tt-cb-pending-ended", 17), ("tt-cb-pending-bad-uid", 17), ("tt-cb-returns-1", 17),
    ("tt-cb-target-ends-inside", 17), ("tt-cb-timeout-inside", 17), ("tt-cb-timeout-after", 17),
    ("tt-cb-timeout-0", 17), ("tt-gpi", 2), ("tt-libc-clock", 6), ("tt-libc-time", 20),
    ("tt-libc-second", 9), ("tt-cache-writes-back", 4), ("tt-cache-invalidates", 3),
    ("tt-cache-writeback-all-contrast", 3), ("tt-cache-time", 8), ("tt-exit-uid-minus-1", 4),
    ("tt-exit-uid-thread", 4), ("tt-exit-uid-deleted", 4), ("tt-exit-first", 4),
    ("tt-exit-same-again", 4), ("tt-exit-second", 4), ("tt-exit-bad-after-good", 4),
    ("tt-exit-uid-0", 4), ("tt-exit-first-again", 4), ("tt-exit-other-thread", 4),
    ("tt-exit-delete-registered", 4), ("tt-dispatch-off", 6), ("tt-alarm-handler", 6),
    ("tt-interrupts-off", 4),
)
_register_campaign_probe("hle-thread-time-calls", "PSP-HLE-THREAD-TIME-001", HLE_THREAD_TIME_ROWS)
HLE_MODULE_CALLS_ROWS = (
    ("mc-id-own", 6), ("mc-id-own-thread", 3), ("mc-id-no-module", 7), ("mc-load", 10),
    ("mc-id-by-address", 10), ("mc-stop-loaded", 1), ("mc-unload-loaded", 2), ("mc-load-missing", 1),
    ("mc-load-missing-ms0", 1), ("mc-load-missing-folder", 1), ("mc-load-empty-path", 1),
    ("mc-load-folder", 1), ("mc-load-no-device", 1), ("mc-load-no-colon", 1), ("mc-load-garbage", 1),
    ("mc-load-empty-file", 1), ("mc-load-opt-low", 3), ("mc-load-opt-high", 3),
    ("mc-load-opt-flags-1", 3), ("mc-load-opt-position-9", 3), ("mc-load-opt-partition-9", 3),
    ("mc-load-opt-size-0", 3), ("mc-load-opt-size-16", 3), ("mc-start", 14), ("mc-start-where", 5),
    ("mc-start-again", 2), ("mc-unload-started", 2), ("mc-stop", 13), ("mc-stop-again", 2),
    ("mc-restart", 5), ("mc-unload", 2), ("mc-unload-again", 0), ("mc-start-unloaded", 1),
    ("mc-stop-unloaded", 1), ("mc-start-result-1", 9), ("mc-start-result-2", 9),
    ("mc-start-result-0x1234", 9), ("mc-start-result-minus-1", 9), ("mc-start-result-0x80020001", 9),
    ("mc-stop-result-1", 8), ("mc-stop-result-2", 8), ("mc-stop-result-minus-1", 8),
    ("mc-start-opt-plain", 11), ("mc-start-opt-zeros", 11), ("mc-start-opt-size-0", 11),
    ("mc-start-opt-size-16", 11), ("mc-start-opt-stack-0x10", 11), ("mc-start-opt-priority-5", 11),
    ("mc-start-opt-priority-0x7f", 11), ("mc-start-opt-partition-9", 11), ("mc-stop-option", 11),
    ("mc-entry-waits", 6), ("mc-wrong-uid-minus-1", 5), ("mc-wrong-uid-0x7fffffff", 5),
    ("mc-wrong-uid-thread", 5), ("mc-wrong-uid-0", 5),
)
_register_campaign_probe("hle-module-calls", "PSP-HLE-MODULE-CALLS-001", HLE_MODULE_CALLS_ROWS)
HLE_MODULE_CALLS_EDGE_ROWS = (
    ("me-busy-start", 20), ("me-busy-stop", 20), ("me-load-cut-52", 1), ("me-load-cut-512", 1),
    ("me-path-kernel", 0), ("me-option-kernel", 1), ("me-args-kernel", 4),
    ("me-start-own", 1), ("me-unload-own", 0), ("me-live-thread", 14), ("me-self-stop", 23),
    ("me-self-stop-args", 23), ("me-self-stop-refused", 23),
)
_register_campaign_probe("hle-module-calls-edge", "PSP-HLE-MODULE-CALLS-002", HLE_MODULE_CALLS_EDGE_ROWS)
# 292 (#5656): the helper ends its own module, alone and with a second thread of its own asleep.
HLE_MODULE_SELF_LIVE_ROWS = tuple((row, 27) for row in (
    "ml-status-beside", "ml-self-0x12", "ml-self-minus-17", "ml-self-args",
    "ml-self-refused", "ml-self-result-0x44", "ml-self-beside", "ml-self-argp-past-ram",
))
_register_campaign_probe("hle-module-self-live", "PSP-HLE-MODULE-SELF-001", HLE_MODULE_SELF_LIVE_ROWS)
# 246 (#5333): the helper is unloaded while something its module_start armed is still to come.
HLE_UNLOAD_ARMED_ROWS = tuple((row, 25) for row in (
    "ua-alarm", "ua-timer", "ua-vblank", "ua-alarm-start-refused", "ua-alarm-own", "ua-timer-own", "ua-vblank-own",
))
_register_campaign_probe("hle-unload-armed", "PSP-HLE-UNLOAD-ARMED-001", HLE_UNLOAD_ARMED_ROWS)
# 247 (#5334): sceRtcRegisterCallback and sceRtcUnregisterCallback.
HLE_RTC_CALLBACK_ROWS = (
    ("rc-stubs", 8), ("rc-alarm-state", 2), ("rc-unregister-unknown", 0), ("rc-register", 14), ("rc-slot-form", 5),
    ("rc-four", 8), ("rc-pending", 14), ("rc-pending-twice", 11), ("rc-wrong-object", 7), ("rc-other-thread", 16),
    ("rc-deleted", 6),
)
_register_campaign_probe("hle-rtc-callback", "PSP-HLE-RTC-CALLBACK-001", HLE_RTC_CALLBACK_ROWS)
# 244 and 245: the rows of 240 and 241, by a program that declares SDK 6.06 first.
_register_campaign_probe("hle-thread-time-calls-sdk6", "PSP-HLE-THREAD-TIME-002",
                         (("sdk6-declare", 2), *HLE_THREAD_TIME_ROWS))
_register_campaign_probe("hle-module-calls-sdk6", "PSP-HLE-MODULE-CALLS-003",
                         (("sdk6-declare", 2), *HLE_MODULE_CALLS_ROWS))

# hle-audio-rest (159, probe_hle_measure.c): #279's rest length after each of 32 blocking
# outputs on a 1024-, 2048- and 4096-frame stereo channel, then the drain and the release.
HLE_AUDIO_REST_FRAMES = (1024, 2048, 4096)
HLE_AUDIO_REST_BLOCKS = 32
HLE_AUDIO_REST_ROWS = tuple(
    row
    for frames in HLE_AUDIO_REST_FRAMES
    for row in ((f"audio-rest-{frames}-reserve", 3),
                *((f"audio-rest-{frames}-b{block:02d}", 5) for block in range(HLE_AUDIO_REST_BLOCKS)),
                (f"audio-rest-{frames}-drain", 4))
)
_register_campaign_probe(
    "hle-audio-rest", "PSP-HLE-AUDIO-REST-001", HLE_AUDIO_REST_ROWS,
)

# hle-audio-rest-short (206, probe_hle_measure.c): #2361's rest after each of 32 blocking outputs
# on short-period shapes (regular stereo channels of 256 and 768 frames, the Output2 slot at 256
# and 768, the SRC channel at 768), then the drain and the release.
HLE_AUDIO_REST_SHORT_SECTIONS = ("ch256", "ch768", "out2-256", "out2-768", "src768")
HLE_AUDIO_REST_SHORT_ROWS = tuple(
    row
    for section in HLE_AUDIO_REST_SHORT_SECTIONS
    for row in ((f"audio-short-{section}-reserve", 3),
                *((f"audio-short-{section}-b{block:02d}", 5) for block in range(HLE_AUDIO_REST_BLOCKS)),
                (f"audio-short-{section}-drain", 5))
)
_register_campaign_probe(
    "hle-audio-rest-short", "PSP-HLE-AUDIO-REST-002", HLE_AUDIO_REST_SHORT_ROWS,
)

# hle-utility-dialogs (161, probe_hle_measure.c): #1386 in game context. Three savedata GETSIZE
# timing runs; then for the gamedata install dialog, netconf (action 0) and game sharing, each
# after its precheck or net setup: one timing run (InitStart to NONE, each status change's
# vblank) and the wrong-state calls in INIT, RUNNING, FINISHED and SHUTDOWN, each on a fresh
# dialog; then the gamedata directory cleanup or the net teardown. No message dialog is opened
# (it leaves RUNNING only through a button or Abort). Every row is emitted on every run with a
# fixed word count; a SKIP row carries its reason in result.
HLE_UTILITY_DIALOGS_STATES = ("init", "running", "finished", "shutdown")
HLE_UTILITY_DIALOGS_ROWS = (
    *((f"savedata-timing-r{run}", 24) for run in (1, 2, 3)),
    ("gamedata-precheck", 5), ("gamedata-timing", 24),
    *((f"gamedata-state-{state}", 21) for state in HLE_UTILITY_DIALOGS_STATES),
    ("gamedata-cleanup", 23),
    ("netconf-setup", 5), ("netconf-timing", 24),
    *((f"netconf-state-{state}", 21) for state in HLE_UTILITY_DIALOGS_STATES),
    ("netconf-teardown", 5),
    ("sharing-setup", 5), ("sharing-timing", 24),
    *((f"sharing-state-{state}", 21) for state in HLE_UTILITY_DIALOGS_STATES),
    ("sharing-teardown", 5),
)
_register_campaign_probe(
    "hle-utility-dialogs", "PSP-HLE-UTILITY-DIALOG-001", HLE_UTILITY_DIALOGS_ROWS,
)

# hle-utility-netconf-sharing (166, probe_hle_measure.c): the game sharing and netconf rows of
# case 161 only, same shapes, game sharing first and netconf last. Case 161's netconf dialog
# stayed RUNNING to the poll cap on boot 204 and the console needed a power cycle (its gamedata
# install dialog did the same on boot 206), and a stuck dialog makes every later dialog cell
# SKIP 5, so game sharing runs before netconf. No savedata, gamedata install or message dialog cell.
HLE_UTILITY_NETCONF_SHARING_ROWS = (
    *(row for row in HLE_UTILITY_DIALOGS_ROWS if row[0].startswith("sharing-")),
    *(row for row in HLE_UTILITY_DIALOGS_ROWS if row[0].startswith("netconf-")),
)
_register_campaign_probe(
    "hle-utility-netconf-sharing", "PSP-HLE-UTILITY-DIALOG-002",
    HLE_UTILITY_NETCONF_SHARING_ROWS,
)

# hle-adhocctl-switch (204, probe_hle_measure.c): #4084's ad hoc control calls with the WLAN
# switch in the position the run finds it; the first and last rows record the switch. A row a
# worker did not reach is SKIP with result 1 (a setup call failed) or 2 (the probe's watchdog
# ended the worker); adhocsw-watchdog is FAIL when either worker was ended that way.
HLE_ADHOCCTL_SWITCH_ROWS = (
    ("adhocsw-switch-begin", 2), ("adhocsw-load", 2), ("adhocsw-init", 4),
    ("adhocsw-handler", 3), ("adhocsw-create", 11), ("adhocsw-create-leave", 11),
    ("adhocsw-connect", 11), ("adhocsw-connect-leave", 11), ("adhocsw-scan", 11),
    ("adhocsw-scan-info", 2), ("adhocsw-connect-empty", 11),
    ("adhocsw-connect-empty-leave", 11), ("adhocsw-term", 6), ("adhocsw-switch-end", 2),
    ("adhocsw-watchdog", 4),
)
_register_campaign_probe(
    "hle-adhocctl-switch", "PSP-HLE-ADHOCCTL-SWITCH-001", HLE_ADHOCCTL_SWITCH_ROWS,
)

# hle-net-args, hle-user-misc, hle-utility-args, hle-impose-language and hle-utility-busy (230 to 234):
# #6094's user calls. Every row is emitted on every run (SKIP rows keep the shape); the parser checks no PSP value.
HLE_NET_ARGS_ROWS = (
    ("netarg-switch-begin", 2), ("netarg-load", 2), ("netarg-ether-preinit", 3), ("netarg-init", 2),
    ("netarg-ether-0", 3), ("netarg-ether-1", 3), ("netarg-ether-2", 3), ("netarg-ether-3", 3),
    ("netarg-ether-4", 3), ("netarg-ether-5", 3), ("netarg-ether-6", 3), ("netarg-ether-7", 3),
    ("netarg-ether-8", 3), ("netarg-ether-9", 3), ("netarg-ntostr", 7), ("netarg-before-init", 4),
    ("netarg-initargs", 11), ("netarg-ctl-init", 1), ("netarg-handlers", 6), ("netarg-delete", 9),
    ("netarg-term-held", 6), ("netarg-reinit", 5), ("netarg-types", 6), ("netarg-teardown", 4),
    ("netarg-switch-end", 2),
)
_register_campaign_probe("hle-net-args", "PSP-HLE-NET-ARGS-001", HLE_NET_ARGS_ROWS)
HLE_USER_MISC_ROWS = (
    ("misc-psid", 4), ("misc-printf", 3), ("misc-time", 9), ("misc-rename", 9), ("misc-rename-cleanup", 4),
)
_register_campaign_probe("hle-user-misc", "PSP-HLE-USER-MISC-001", HLE_USER_MISC_ROWS)
HLE_UTILITY_ARGS_ROWS = (
    ("utilarg-none-savedata", 7), ("utilarg-none-msg", 7), ("utilarg-none-osk", 7), ("utilarg-none-netconf", 7),
    ("utilarg-none-gamedata", 7), ("utilarg-none-sharing", 7), ("utilarg-size-savedata", 9),
    ("utilarg-size-msg", 9), ("utilarg-size-osk", 9), ("utilarg-size-netconf", 9), ("utilarg-size-gamedata", 9),
    ("utilarg-size-sharing", 9), ("utilarg-opened", 2),
)
_register_campaign_probe("hle-utility-args", "PSP-HLE-UTILITY-ARGS-001", HLE_UTILITY_ARGS_ROWS)
HLE_IMPOSE_LANGUAGE_ROWS = (("impose-same", 4), ("impose-other", 6), ("impose-range", 12))
_register_campaign_probe("hle-impose-language", "PSP-HLE-IMPOSE-LANG-001", HLE_IMPOSE_LANGUAGE_ROWS)
HLE_UTILITY_BUSY_ROWS = (
    ("utilbusy-init-msg", 6), ("utilbusy-init-osk", 6), ("utilbusy-init-netconf", 6), ("utilbusy-init-gamedata", 6),
    ("utilbusy-init-sharing", 6), ("utilbusy-init-savedata", 3), ("utilbusy-running-msg", 6),
    ("utilbusy-running-osk", 6), ("utilbusy-running-netconf", 6), ("utilbusy-running-gamedata", 6),
    ("utilbusy-running-sharing", 6), ("utilbusy-running-savedata", 3), ("utilbusy-finished-msg", 6),
    ("utilbusy-finished-osk", 6), ("utilbusy-finished-netconf", 6), ("utilbusy-finished-gamedata", 6),
    ("utilbusy-finished-sharing", 6), ("utilbusy-finished-savedata", 3), ("utilbusy-after-msg", 6),
    ("utilbusy-after-osk", 6), ("utilbusy-after-netconf", 6), ("utilbusy-after-gamedata", 6),
    ("utilbusy-after-sharing", 6), ("utilbusy-after-savedata", 3), ("utilbusy-dialog", 8),
)
_register_campaign_probe("hle-utility-busy", "PSP-HLE-UTILITY-BUSY-001", HLE_UTILITY_BUSY_ROWS)
# hle-libc-pointers (236): kernel addresses of the probe's own memory, #6094 too.
HLE_LIBC_POINTERS_ROWS = (("libcptr-time", 15), ("libcptr-day", 12), ("libcptr-zone", 12), ("libcptr-module", 4))
_register_campaign_probe("hle-libc-pointers", "PSP-HLE-LIBC-PTR-001", HLE_LIBC_POINTERS_ROWS)
# hle-async-pools (291): asking again after a background read was collected (#5868), pool details (#2397).
HLE_ASYNC_POOLS_ROWS = (
    ("as-idle", 10), ("as-wait", 14), ("as-poll", 14), ("as-stat1", 14), ("as-stat0", 14), ("as-waitcb", 14),
    ("as-held", 18), ("as-running", 18), ("as-open", 8), ("as-missing", 10), ("as-close", 9), ("fpl-stride", 12),
    ("fpl-option", 12), ("fpl-align", 10), ("fpl-order", 8), ("fpl-free", 7), ("fpl-create", 3), ("vpl-create", 12),
    ("vpl-odd", 12), ("vpl-place", 16), ("vpl-holes", 9), ("vpl-fit", 9), ("vpl-size", 9), ("vpl-free", 5),
    ("pool-alarm", 7),
)
_register_campaign_probe("hle-async-pools", "PSP-HLE-ASYNC-POOLS-001", HLE_ASYNC_POOLS_ROWS)

# hle-adhoc-pdp (207, probe_hle_measure.c): #4740's lone-console ad hoc PDP sockets, built on
# case 204's two workers. The group is created before the address is read: a PSP has no local
# address before a group. A row a worker did not reach is SKIP with result 1 (a setup call
# failed), 2 (the probe's watchdog ended the worker) or 3 (no datagram sent to the console's own
# address arrived, so the buffer rows cannot be measured); pdp-term is FAIL when the teardown
# left a socket, the handler, a library or a module; pdp-watchdog is FAIL when either worker was
# ended that way or pdp-term is FAIL. No row carries a MAC byte.
HLE_ADHOC_PDP_ROWS = (
    ("pdp-switch-begin", 2), ("pdp-load", 2), ("pdp-init", 3), ("pdp-handler", 3),
    ("pdp-create", 11), ("pdp-mac", 2), ("pdp-create-args", 10), ("pdp-sockets", 6),
    ("pdp-self-group", 9), ("pdp-buf-1024x200", 12),
    ("pdp-buf-400x200", 12), ("pdp-buf-1024x4", 12), ("pdp-buf-128x200", 12),
    ("pdp-buf-4096x4", 12), ("pdp-buf-1024x1", 12), ("pdp-buf-1024x8", 12),
    ("pdp-recv-short", 6), ("pdp-send-len", 6), ("pdp-leave", 11), ("pdp-term", 9),
    ("pdp-switch-end", 2), ("pdp-watchdog", 4),
)
_register_campaign_probe(
    "hle-adhoc-pdp", "PSP-HLE-ADHOC-PDP-001", HLE_ADHOC_PDP_ROWS,
)

# hle-first-calls (348, probe_hle_measure.c): #6328's and #1986's sceVaudio, sceNp, scePauth and sceUsb. A row is SKIP
# when its library was not linked or its Init was refused; control is FAIL when the lookups it needs are missing.
HLE_FIRST_CALLS_ROWS = (
    ("control", 5), ("sdk", 3), ("va-load", 24), ("va-link", 5), ("va-idle", 4), ("va-alc-before", 5), ("va-alc-held", 6),
    ("va-alc-playing", 6), ("va-alc-after", 6), ("va-effect", 10), ("va-samples", 20), ("va-rates", 16),
    ("va-formats", 9), ("va-order", 5), ("va-output", 10), ("va-volume", 8), ("va-playing", 10), ("va-held", 10),
    ("va-src-held", 6), ("va-out2-held", 7), ("va-unload", 6), ("np-load-net", 6), ("np-load-common", 24),
    ("np-load-service", 24), ("np-link", 4), ("np-init", 1), ("np-get", 8), ("np-service", 3), ("np-get-service", 8),
    ("np-service-term", 1), ("np-term", 1), ("np-net", 1), ("np-net-init", 1), ("np-net-get", 8),
    ("np-net-service", 3), ("np-net-get-service", 8), ("np-net-service-term", 1), ("np-net-term", 2),
    ("np-unload", 8), ("pauth-find", 7), ("pauth-modules", 24), ("pauth-file", 24), ("pauth-start", 3),
    ("pauth-call", 19), ("pauth-unload", 2), ("usb-state", 7), ("usb-invented", 5), ("usb-mod-1", 24),
    ("usb-mod-2", 24), ("usb-mod-3", 24), ("usb-mod-4", 24), ("usb-mod-5", 24), ("usb-drivers", 5),
    ("usb-refused", 4), ("usb-unload", 6), ("usb-after", 2), ("late-load", 8), ("late-get", 8), ("late-service", 3),
    ("late-init", 5), ("late-get-after", 8), ("late-unload", 8),
)
_register_campaign_probe("hle-first-calls", "PSP-HLE-FIRST-CALLS-001", HLE_FIRST_CALLS_ROWS)

# hle-net-teardown (349, probe_hle_measure.c): #5679's and #4323's network teardown. Each word of a script row is one step
# of its script; a row's result counts the steps that were not made.
HLE_NET_TEARDOWN_ROWS = (
    ("control", 11), ("sdk", 3), ("switch-begin", 2), ("refused-pools", 11), ("callout-priority", 18),
    ("netintr-priority", 18), ("two-wrong", 14), ("load-order", 14), ("before-init", 23), ("chain", 24),
    ("threads-1", 24), ("threads-2", 24), ("second-chain", 24), ("small-pools", 15), ("inet-under-resolver", 21),
    ("inet-under-apctl", 23), ("net-under-inet", 19), ("net-under-resolver", 21), ("net-under-apctl", 23),
    ("net-first", 24), ("game-cancel", 20), ("game-again", 16), ("unload-inet", 17), ("unload-inet-full", 23),
    ("unload-both", 19), ("unload-both-again", 16), ("unload-common", 20), ("unload-common-again", 16),
    ("switch-end", 2),
)
_register_campaign_probe("hle-net-teardown", "PSP-HLE-NET-TEARDOWN-001", HLE_NET_TEARDOWN_ROWS)

# hle-disc-stat (350, probe_hle_measure.c): #6331's and #6326's stat words, path forms and seeks of a game disc, and the UMD
# callback. Every row but the first is SKIP without a disc in the drive.
HLE_DISC_STAT_ROWS = (
    ("drive", 6), ("control", 11), ("stat-no-sdk", 24), ("sdk", 3), ("stat-sfo", 24), ("stat-umd-data", 24),
    ("stat-sysdir", 24), ("stat-game", 24), ("stat-root", 24), ("stat-missing", 24), ("stat-font", 24),
    ("stat-own", 24), ("dread-sfo", 24), ("dread-umd-data", 24), ("dread-sysdir", 24), ("dread-game", 24),
    ("dread-dot", 24), ("dread-dotdot", 24), ("dread-font", 24), ("dread-own", 24), ("lists", 24), ("raw-sfo", 5),
    ("raw-umd-data", 5), ("raw-sysdir", 5), ("raw-game", 5), ("raw-root", 5), ("raw-game-dot", 5), ("dates", 20),
    ("path-0", 24), ("path-1", 24), ("path-2", 24), ("path-3", 24), ("path-4", 24), ("path-5", 24), ("chdir", 24),
    ("relative-0", 24), ("relative-1", 24), ("chdir-thread", 2), ("seek-sfo-0", 24), ("seek-sfo-1", 24),
    ("seek32-sfo", 24), ("read-sfo", 18), ("seek-umd-data-0", 24), ("seek-umd-data-1", 24), ("seek32-umd-data", 24),
    ("read-umd-data", 18), ("seek-raw", 24), ("lbn", 17), ("register", 11), ("activate-ready", 15), ("off-0", 24),
    ("on-0", 24), ("off-1", 24), ("on-1", 24), ("off-2", 24), ("on-2", 24), ("off-3", 24), ("on-3", 24),
    ("off-4", 24), ("on-4", 24), ("off-5", 24), ("on-5", 24), ("off-6", 24), ("on-6", 24), ("off-7", 24),
    ("on-7", 24), ("off-8", 24), ("on-8", 24), ("off-times", 9), ("on-times-look", 9), ("on-times-cb", 9),
    ("on-times-timer", 9), ("drive-end", 6),
)
_register_campaign_probe("hle-disc-stat", "PSP-HLE-DISC-STAT-001", HLE_DISC_STAT_ROWS)

# hle-sound-codecs (351, probe_hle_measure.c): #286's sceAudiocodec parameter words and #2807's sceMp3 songs. The program's
# comment names every word; t- rows hold times and counts, everything else repeats.
HLE_SOUND_CODECS_ROWS = (
    ("control", 10), ("old-begin", 3), ("old-44100-open", 46), ("old-44100-00", 60), ("old-48000-open", 46),
    ("old-48000-00", 60), ("old-32000-open", 46), ("old-32000-00", 60), ("old-end", 4), ("sdk", 3), ("p-2822", 37),
    ("p-282e", 37), ("p-2845", 37), ("p-285c", 37), ("p-2874", 37), ("p-288b", 37), ("p-28b9", 37), ("p-28e8", 37),
    ("p-28ff", 37), ("p-2417", 37), ("p-2422", 37), ("p-242e", 37), ("p-2445", 37), ("p-245c", 37), ("p-482e", 37),
    ("p-485c", 37), ("p-48ff", 37), ("p-4422", 37), ("p-085c", 37), ("p-285c-header", 37), ("a-00", 37),
    ("a-01", 37), ("a-02", 37), ("a-03", 37), ("a-04", 37), ("a-05", 37), ("a-06", 37), ("a-07", 37), ("a-08", 37),
    ("a-09", 37), ("a-0a", 37), ("a-0b", 37), ("a-0c", 37), ("a-0d", 37), ("a-0e", 37), ("a-0f", 37), ("m-tone", 37),
    ("p-pcm-stereo", 65), ("p-pcm-mono", 65), ("a-pcm-04", 65), ("a-pcm-0b", 65), ("a-pcm-0e", 65), ("m-pcm", 65),
    ("mp3-begin", 1), ("song-open", 46), ("song-00", 60), ("song-01", 60), ("song-02", 60), ("song-03", 60),
    ("song-04", 60), ("song-05", 60), ("song-06", 60), ("song-07", 60), ("song-08", 60), ("song-09", 60),
    ("song-10", 60), ("song-11", 60), ("song-12", 60), ("song-13", 60), ("song-14", 60), ("song-15", 60),
    ("song-16", 60), ("song-17", 60), ("song-pcm-0", 65), ("song-pcm-1", 65), ("song-pcm-50", 65), ("loop-open", 46),
    ("loop-00", 60), ("loop-01", 60), ("loop-02", 60), ("loop-03", 60), ("loop-04", 60), ("loop2-open", 46),
    ("loop2-00", 60), ("loop2-01", 60), ("loop2-02", 60), ("loop2-03", 60), ("loop2-04", 60), ("loop2-05", 60),
    ("loop2-06", 60), ("loop2-07", 60), ("loop2-08", 60), ("loop2-09", 60), ("loop2-10", 60), ("loop2-11", 60),
    ("under-open", 46), ("under-00", 60), ("under-01", 60), ("under-02", 60), ("under-feed", 18), ("under-03", 60),
    ("under-04", 60), ("broken-open", 46), ("broken-00", 60), ("broken-01", 60), ("broken-02", 60),
    ("broken-03", 60), ("broken-04", 60), ("broken-05", 60), ("reset-open", 46), ("reset-play", 60), ("reset-0", 18),
    ("reset-0-play", 60), ("reset-10", 18), ("reset-10-play", 60), ("reset-39", 18), ("reset-39-play", 60),
    ("reset-40", 18), ("reset-40-play", 60), ("reset-minus", 18), ("reset-minus-play", 60), ("big-open", 46),
    ("big-00", 60), ("big-01", 60), ("start-open", 46), ("start-00", 60), ("start-01", 60), ("start-02", 60),
    ("id3-open", 46), ("id3-00", 60), ("id3-01", 60), ("fmt-48000-open", 46), ("fmt-48000-00", 60),
    ("fmt-32000-open", 46), ("fmt-32000-00", 60), ("fmt-320k-open", 46), ("fmt-320k-00", 60), ("fmt-22050-open", 46),
    ("fmt-22050-00", 60), ("fmt-mono-open", 46), ("fmt-mono-00", 60), ("songs-released", 14), ("t-control-own", 27),
    ("t-p-282e-own", 13), ("t-p-285c-own", 13), ("t-p-28ff-own", 13), ("t-p-242e-own", 13), ("t-a-04-own", 13),
    ("t-a-0b-own", 13), ("t-a-0e-own", 13), ("t-m-tone-own", 13), ("t-mp3-own", 13), ("clock-333", 3),
    ("t-control-333", 27), ("t-p-282e-333", 13), ("t-p-285c-333", 13), ("t-p-28ff-333", 13), ("t-p-242e-333", 13),
    ("t-a-04-333", 13), ("t-a-0b-333", 13), ("t-a-0e-333", 13), ("t-m-tone-333", 13), ("t-mp3-333", 13),
    ("clock-back", 3), ("p-broken", 30), ("a-broken", 30), ("p-285c-zero20", 37), ("p-2800", 37), ("p-2801", 37),
    ("p-2900", 37), ("p-2a00", 37), ("p-2bff", 37), ("p-205c", 37), ("p-2c5c", 37), ("p-305c", 37), ("p-345c", 37),
    ("p-385c", 37), ("p-3c5c", 37), ("p-5c5c", 37), ("p-685c", 37), ("p-e85c", 37), ("p-0000", 37), ("p-5c28", 37),
    ("p-ffff", 37), ("a-10", 37), ("a-20", 37), ("a-5c28", 37), ("a-ffff", 37), ("early", 17),
    ("reserve-refused", 6), ("handles-full", 4), ("low", 26), ("bad-1", 17), ("bad-0", 17), ("bad-2", 17),
    ("bad-minus", 17), ("bad-max", 17), ("mp3-end", 7), ("unload", 3),
)
_register_campaign_probe("hle-sound-codecs", "PSP-HLE-SOUND-CODECS-001", HLE_SOUND_CODECS_ROWS)

# hle-mpeg-sizes (352, probe_hle_measure.c): #302's movies of other sizes, mode 2 buffers, feeds that end early and times. The
# program's comment names every word; t- rows hold times and counts and e- rows one time, everything else repeats.
HLE_MPEG_SIZES_ROWS = (
    ("control", 14), ("q1-widths", 35), ("q1-heights", 35), ("q1-narrow", 35), ("q1-low", 35), ("q1-real", 35),
    ("q2-widths", 35), ("q2-heights", 35), ("q2-narrow", 35), ("q2-low", 35), ("q2-real", 35), ("q3-widths", 35),
    ("q3-heights", 35), ("q3-narrow", 35), ("q3-low", 35), ("q3-real", 35), ("init1-0", 57), ("init1-1", 57),
    ("init1-2", 57), ("init1-3", 57), ("init1-4", 57), ("init1-5", 57), ("init1-6", 57), ("init2-0", 57),
    ("init2-1", 57), ("init3-0", 57), ("grey", 66), ("tint", 66), ("y-480x272", 66), ("c-480x272", 66),
    ("y-368x208", 66), ("c-368x208", 66), ("y-400x224", 66), ("c-400x224", 66), ("y-240x128", 66), ("c-240x128", 66),
    ("y-464x272", 66), ("c-464x272", 66), ("y-48x32", 66), ("c-48x32", 66), ("y-16x16", 66), ("c-16x16", 66),
    ("r-y", 63), ("r-height", 63), ("r-tall", 63), ("r-width", 63), ("r-x", 63), ("r-368", 63), ("c16-0", 54),
    ("c16-1", 54), ("d-480x272", 38), ("d-480x272-seen", 47), ("d-368x208", 38), ("d-368x208-seen", 47),
    ("d-400x224", 38), ("d-400x224-seen", 47), ("d-240x128", 38), ("d-240x128-seen", 47), ("d-240x136", 38),
    ("d-240x136-seen", 47), ("d-480x270", 38), ("d-480x270-seen", 47), ("d-400-in-480", 38),
    ("d-400-in-480-seen", 47), ("d-368-m2", 38), ("d-368-m2-seen", 47), ("d-400-m2", 38), ("d-400-m2-seen", 47),
    ("d-368-rgb", 38), ("d-368-rgb-seen", 47), ("d-400-rgb", 38), ("d-400-rgb-seen", 47), ("m2-eight", 42),
    ("m2-header", 9), ("m2-mode1", 11), ("m2-16", 18), ("m2-stop", 8), ("e-0-stop", 31), ("e-0-more", 31),
    ("e-1-stop", 31), ("e-1-more", 31), ("e-2-stop", 31), ("e-2-more", 31), ("e-5-stop", 31), ("e-5-more", 31),
    ("e-group-stop", 31), ("e-group-more", 31), ("a-285c", 40), ("a-285c-silent", 40), ("a-2822", 40), ("a-282e", 40),
    ("t-control-own", 27), ("t-rgb-own", 18), ("t-big-own", 18), ("t-yuv-own", 36), ("t-368-own", 36),
    ("t-m2-own", 27), ("t-csc-own", 27), ("t-atrac-own", 28), ("clock-333", 3), ("t-control-333", 27),
    ("t-rgb-333", 18), ("t-big-333", 18), ("t-yuv-333", 36), ("t-368-333", 36), ("t-m2-333", 27), ("t-csc-333", 27),
    ("t-atrac-333", 28), ("clock-back", 3), ("fresh", 6), ("copy-2-2", 19), ("copy-2-1", 19), ("copy-1-2", 19),
    ("end", 6), ("unload", 2),
)
_register_campaign_probe("hle-mpeg-sizes", "PSP-HLE-MPEG-SIZES-001", HLE_MPEG_SIZES_ROWS)

# hle-savedata-codes (353, probe_hle_measure.c): #1386's savedata answers. The program's comment names every word, and which
# are times or free figures.
HLE_SAVEDATA_CODES_ROWS = (
    ("control", 12), ("saves", 16), ("files", 12), ("load-key-full", 24), ("load-key-roomy", 24),
    ("load-key-small", 24), ("load-key-half", 24), ("load-key-zero", 24), ("load-key-noname", 24),
    ("load-key-nofile", 24), ("load-key-null", 24), ("load-bare-full", 24), ("load-bare-roomy", 24),
    ("load-bare-small", 24), ("load-bare-half", 24), ("load-bare-zero", 24), ("load-bare-noname", 24),
    ("load-bare-nofile", 24), ("load-bare-null", 24), ("list-0", 24), ("list-1", 24), ("list-2", 24), ("list-3", 24),
    ("list-4", 24), ("list-5", 24), ("gs-fits", 14), ("gs-fits-none", 14), ("gs-fits-other", 14),
    ("gs-fits-normal", 14), ("gs-fits-two", 14), ("gs-over", 14), ("gs-over-other", 14), ("gs-over-normal", 14),
    ("gs-over-two", 14), ("gs-null", 14), ("edge-need-missing", 12), ("edge-need", 12), ("edge-need-other", 12),
    ("edge-need-normal", 12), ("edge-write", 12), ("edge-write-other", 12), ("make-good", 24), ("make-nodata", 24),
    ("make-over", 24), ("make-nobuffer", 24), ("make-noname", 24), ("make-nosave", 24), ("make-nogame", 24),
    ("make-sfo", 24), ("make-nokey", 24), ("make-again", 24), ("change-good", 24), ("change-nodata", 24),
    ("change-over", 24), ("change-nobuffer", 24), ("change-noname", 24), ("change-nosave", 24), ("change-nogame", 24),
    ("change-sfo", 24), ("change-nokey", 24), ("change-again", 24), ("erase-secure", 24), ("key-data-minus", 24),
    ("key-data-half", 24), ("key-data-empty", 24), ("key-data-plus", 24), ("key-data-changed", 24),
    ("key-data-gone", 24), ("key-sfo-magic", 24), ("key-sfo-title", 24), ("key-sfo-params", 24), ("key-sfo-half", 24),
    ("key-sfo-empty", 24), ("key-restored", 24), ("bare-data-minus", 24), ("bare-data-half", 24),
    ("bare-data-empty", 24), ("bare-data-plus", 24), ("bare-data-changed", 24), ("bare-data-gone", 24),
    ("bare-sfo-magic", 24), ("bare-sfo-title", 24), ("bare-sfo-params", 24), ("bare-sfo-half", 24),
    ("bare-sfo-empty", 24), ("bare-restored", 24), ("t-getsize", 24), ("t-list", 24), ("t-sizes", 24),
    ("t-autoload", 24), ("t-readdata", 24), ("t-autosave", 24), ("t-makedata", 24), ("t-writedata", 24),
    ("moment-0", 20), ("moment-1", 20), ("moment-2", 20), ("no-update", 6), ("no-poll-0", 6), ("no-poll-1", 6),
    ("no-poll-2", 6), ("clean", 10), ("clean-list", 3), ("modes", 14),
)
_register_campaign_probe("hle-savedata-codes", "PSP-HLE-SAVEDATA-CODES-001", HLE_SAVEDATA_CODES_ROWS)

# #6301. A known control precedes each observation, including the isolated fault cases.
PENDING_HLE = (
    (310, "hle-mpeg-atrac", ("empty", "avc-au", "atrac-au", "rgb", "yuv", "audio", "csc", "copy")),
    (314, "hle-printf", ("answer",)),
    (315, "hle-callback-nids", ("answer",)),
    (316, "sas-grain-step", ("init64", "init96", "init128", "set64", "set96", "set128")),
    (317, "hle-mpeg-size", ("answer",)),
    (318, "hle-atrac-end", ("answer",)),
    (319, "hle-icache", ("answer",)),
    (320, "hle-icache-range", ("answer",)),
    (321, "hle-loadexec", ("answer",)),
    (322, "hle-module-id", ("answer",)),
    (323, "hle-mpeg-restart", ("first", "reopen", "stop", "flush")),
    (324, "hle-mpeg-unreg", ("answer",)),
    (325, "hle-printf-null", ("answer",)),
    (326, "hle-printf-bad", ("answer",)),
    (327, "hle-kprintf-null", ("answer",)),
    (328, "hle-kprintf-bad", ("answer",)),
    (329, "hle-mpeg-size-header", ("answer",)),
    (330, "hle-mpeg-size-out", ("answer",)),
    (331, "hle-icache-null", ("answer",)),
    (332, "hle-icache-odd", ("answer",)),
    (333, "hle-icache-end", ("answer",)),
    (334, "hle-loadexec-null", ("answer",)),
    (335, "hle-loadexec-size", ("answer",)),
)
for _number, _case, _answers in PENDING_HLE:
    _register_campaign_probe(_case, f"PSP-HLE-{_number}", {"control": 0, **dict.fromkeys(_answers, 8)})

# hle-mpeg-lifecycle (260, probe_hle_measure.c): #6094's sceMpegInit and sceMpegFinish. A row is SKIP
# when the library was not linked or an earlier call did not return (that call's row is TIMEOUT).
HLE_MPEG_LIFECYCLE_ROWS = (
    ("ml-load", 4), ("ml-init", 0), ("ml-init-twice", 0), ("ml-sizes-inited", 2), ("ml-create-inited", 2),
    ("ml-delete-inited", 1), ("ml-finish", 0), ("ml-finish-twice", 0), ("ml-init-again", 0), ("ml-finish-again", 0),
    ("ml-sizes-finished", 2), ("ml-create-finished", 2), ("ml-delete-finished", 1), ("ml-unload", 2),
    ("ml-reload", 4), ("ml-sizes-fresh", 2), ("ml-create-fresh", 2), ("ml-delete-fresh", 1), ("ml-finish-fresh", 0),
    ("ml-init-live", 0), ("ml-create-live", 2), ("ml-finish-live", 0), ("ml-init-over-live", 0),
    ("ml-delete-after-finish", 1), ("ml-finish-last", 0), ("ml-unload-last", 2),
)
_register_campaign_probe(
    "hle-mpeg-lifecycle", "PSP-HLE-MPEG-LIFECYCLE-001", HLE_MPEG_LIFECYCLE_ROWS,
)
# hle-psmf-player (261, probe_hle_measure.c): #6094's scePsmfPlayer from Create to Delete. A call's row
# carries the status right after it, whether the player word is set and the call's microseconds. Every
# player row is SKIP on a console where no module brings the library.
HLE_PSMF_PLAYER_CALLS = (
    "pp-create-no-init", "pp-mpeg-init", "pp-create-small", "pp-create-prio-low", "pp-create-prio-high", "pp-create",
    *(f"pp-init-{call}" for call in ("update", "start", "audio-size")),
    *(f"pp-config-{value}" for value in ("loop-0", "loop-1", "loop-2", "loop-neg", "pixel-neg2", "pixel-neg1",
                                         "pixel-0", "pixel-4", "key-2", "key-neg", "pixel-3")),
    "pp-temp-small", "pp-temp", "pp-temp-twice", "pp-set", "pp-set-twice",
    *(f"pp-standby-{call}" for call in ("temp", "update", "audio-size")),
    "pp-start", "pp-start-twice",
    *(f"pp-playing-{call}" for call in ("update", "audio-size", "config", "temp")),
    "pp-play",
    "pp-played-update", "pp-played-break", "pp-break-twice", "pp-stop", "pp-stop-twice", "pp-restart", "pp-restop",
    "pp-release", "pp-release-twice", "pp-delete",
    *(f"pp-gone-{call}" for call in ("delete", "update", "stop", "break", "release", "audio-size", "config", "temp",
                                     "set", "start")),
    "pp-state-create", "pp-init-release", "pp-init-stop", "pp-init-break", "pp-state-temp", "pp-set-missing",
    "pp-state-set", "pp-start-codec", "pp-start-stream", "pp-start-mode", "pp-standby-stop", "pp-standby-break",
    "pp-state-start", "pp-state-delete",
    "pp-again-create", "pp-again-temp", "pp-again-set", "pp-again-start", "pp-delete-playing", "pp-third-create",
    "pp-create-over", "pp-delete-last", "pp-mpeg-finish",
)
HLE_PSMF_PLAYER_ROWS = (
    ("pp-load", 4), ("pp-console-modules", 13), ("pp-named-modules", 3), ("pp-movie", 1),
    *((call, 6 if call == "pp-play" else 3) for call in HLE_PSMF_PLAYER_CALLS),
    ("pp-unload", 0), ("pp-unload-mpeg", 2),
)
_register_campaign_probe(
    "hle-psmf-player", "PSP-HLE-PSMF-PLAYER-001", HLE_PSMF_PLAYER_ROWS,
)

# hle-mpeg-ycbcr (262, probe_hle_measure.c): case 151's YCbCr cells (#302) in a form a run can count
# with: this fixed list, PASS once a cell's call ran, and one decode in mode 3.
HLE_MPEG_YCBCR_ROWS = (
    ("yc-load", 4), ("yc-init", 0), ("yc-memory", 2), ("yc-m1-open", 7),
    *((f"yc-qsize-m{mode}", 18) for mode in ("1", "0", "2", "3", "4", "neg")),
    ("yc-m1-init", 2), ("yc-m1-after-init", 19), ("yc-m1-decode-1", 6), ("yc-m1-decode-2", 6), ("yc-m1-decode-3", 6),
    ("yc-m1-picture", 19), ("yc-detail", 16),
    *((f"yc-csc-{name}", 8) for name in (
        "full", "planes80", "head0", "swap02", "sub", "x-odd", "x16", "w-odd", "wide", "tall", "neg", "empty", "fw480",
        "fw256", "sub-y0", "sub-y1", "sub-y32", "sub-y160", "sub-y161", "sub-y200", "sub-yneg", "sub-h-odd", "y16-hrest",
        "y16-hfull")),
    *(row for name in ("5650", "5551", "4444", "8888") for row in ((f"yc-format-{name}", 0), (f"yc-csc-{name}", 8))),
    ("yc-m1-stop", 1), ("yc-direct-1", 6), ("yc-direct-2", 6), ("yc-direct-picture", 5), ("yc-direct-stop", 1),
    ("yc-m1-close", 4),
    ("yc-m2-open", 7), ("yc-m2-init", 2), ("yc-m2-after-init", 19), ("yc-m2-decode-1", 6), ("yc-m2-decode-2", 6),
    ("yc-m2-picture", 19), ("yc-m2-csc", 8), ("yc-m2-stop", 1), ("yc-m2-close", 4),
    ("yc-m3-open", 7), ("yc-m3-init", 2), ("yc-m3-after-init", 19), ("yc-m3-decode-1", 6), ("yc-m3-picture", 19),
    ("yc-m3-close", 4), ("yc-finish", 0), ("yc-unload", 2),
)
_register_campaign_probe(
    "hle-mpeg-ycbcr", "PSP-MPEG-YCBCR-001", HLE_MPEG_YCBCR_ROWS,
)

# Case 263. Each getter records its own return even when it found no access unit.
def _mpeg_feed_rows(name: str) -> tuple[tuple[str, int], ...]:
    rows = [("open", 7), ("put", 7)]
    for index in range(6):
        if (name in ("more", "empty") and index == 2) or (name == "early" and index == 4):
            rows.append(("next", 7))
        rows.append((f"get{index}", 11))
    rows.extend((("drain", 11), ("close", 4)))
    return tuple((f"mf-{name}-{step}", words) for step, words in rows)


_register_campaign_probe("hle-mpeg-feed", "PSP-MPEG-FEED-001", (
    ("mf-load", 4), ("mf-init", 0), ("mf-memory", 2),
    *(row for name in ("dry", "more", "empty", "early", "whole") for row in _mpeg_feed_rows(name)),
    ("mf-finish", 0), ("mf-unload", 2),
))


# hle-mpeg-csc16 (305, probe_hle_measure.c): #302's conversion of a whole picture into 5650, 5551 and 4444.
# A 15-word row says what changed in the destination; the pixels themselves are in the run's private files.
HLE_MPEG_CSC16_ROWS = (
    ("csc16-load", 4), ("csc16-init", 0), ("csc16-memory", 2), ("csc16-open", 7), ("csc16-ycbcr", 2),
    ("csc16-decode-1", 6), ("csc16-decode-2", 6), ("csc16-game-5650", 15), ("csc16-decode-3", 6),
    ("csc16-game-5551", 15), ("csc16-decode-4", 6), ("csc16-game-4444", 15), ("csc16-pattern", 2),
    *((f"csc16-{name}", 15) for name in (
        "full-4444", "key", "full-5650", "full-5551", "w64-h64", "w64", "h64", "h16", "w32", "w96", "w128", "w240",
        "w256", "w464", "x16", "y16", "fw480", "fw768", "fw1024", "fw256", "video")),
    ("csc16-decode-5", 6), ("csc16-pattern-again", 2), ("csc16-late-5650", 15), ("csc16-stop", 1), ("csc16-direct-1", 6),
    *(row for number, name in ((2, "5650"), (3, "5551"), (4, "4444"))
      for row in ((f"csc16-direct-{number}", 6), (f"csc16-direct-{name}", 15))),
    ("csc16-direct-stop", 1), ("csc16-close", 4), ("csc16-finish", 0), ("csc16-unload", 2),
)
_register_campaign_probe(
    "hle-mpeg-csc16", "PSP-MPEG-CSC16-001", HLE_MPEG_CSC16_ROWS,
)

# hle-mpeg-rest (301, probe_hle_measure.c): #302's calls that no PSP had answered. A sceMpegGetAvcAu row starts
# with the access unit's size, which names the picture; a picture row with what was written over 0x5A5A.
HLE_MPEG_REST_ROWS = (
    ("mr-load", 4), ("mr-init", 0), ("mr-memory", 2), ("mr-open", 7), ("mr-pcm-size", 2),
    ("mr-pcm-regist", 0), ("mr-data-regist", 0), ("mr-pcm-empty", 8), ("mr-data-empty", 8), ("mr-au-empty", 7),
    ("mr-fill", 4), ("mr-pcm-none", 8), ("mr-data-none", 8), ("mr-au-1", 7), ("mr-au-2", 7),
    ("mr-pcm-unregist", 0), ("mr-data-unregist", 0),
    ("mr-skip-on", 0), ("mr-skip-1", 7), ("mr-skip-2", 7), ("mr-skip-3", 7),
    ("mr-skip-off", 0), ("mr-shown-1", 7), ("mr-shown-2", 7),
    ("mr-mode-2", 0), ("mr-mode-2-au", 7), ("mr-mode-neg", 0), ("mr-mode-neg-au", 7), ("mr-mode-0", 0), ("mr-mode-0-au", 7),
    ("mr-flush-one", 8), ("mr-one-1", 7), ("mr-one-fill", 4), ("mr-one-2", 7), ("mr-one-3", 7),
    ("mr-flush-all", 8), ("mr-all-1", 7), ("mr-all-fill", 4), ("mr-all-2", 7), ("mr-all-3", 7), ("mr-close", 4),
    ("mr-open-2", 7), ("mr-init-1", 2), ("mr-decode-1", 6), ("mr-decode-2", 6), ("mr-decode-3", 6), ("mr-init-2", 0),
    ("mr-copy", 10), ("mr-copied", 22), ("mr-copy-swapped", 10), ("mr-swapped", 22), ("mr-copy-same", 10),
    ("mr-format-5650", 0), ("mr-5650-whole", 22),
    *((f"mr-{name}", 22) for name in ("w16", "w32", "w48", "w96", "w128", "w256", "x16", "x32", "y16", "fw480", "fw1024")),
    ("mr-format-5551", 0), ("mr-5551-whole", 22), ("mr-format-4444", 0), ("mr-4444-whole", 22),
    ("mr-stop", 1), ("mr-direct-first", 6),
    *(row for name in ("5650", "5551", "4444")
      for row in ((f"mr-decode-{name}", 0), (f"mr-direct-{name}", 6), (f"mr-direct-{name}-to", 22))),
    ("mr-decoder-flush", 0), ("mr-direct-stop", 1), ("mr-close-2", 4), ("mr-finish", 0), ("mr-unload", 2),
)
_register_campaign_probe(
    "hle-mpeg-rest", "PSP-MPEG-REST-001", HLE_MPEG_REST_ROWS,
)

# hle-utility-attended-netconf, -sharing and -gamedata (189-191, probe_hle_measure.c): #1386's
# ATTENDED runs, one dialog type per launch. A person at the console dismisses the dialog by hand,
# so the run can reach FINISHED, which no unattended run did (boots 204, 206 and 211 each stuck
# RUNNING to the poll cap). Each: its net setup or gamedata precheck (case 161's record), the
# attended run in the timing record's 24-word layout, the first ShutdownStart made in each status
# (NONE, INIT, RUNNING, FINISHED, SHUTDOWN; four words each), then its net teardown or gamedata
# cleanup (case 161's record).
HLE_UTILITY_ATTENDED_SHUTDOWN_WORDS = 20
HLE_UTILITY_ATTENDED_ROWS = {
    "netconf": (("netconf-setup", 5), ("netconf-attended", 24),
                ("netconf-attended-shutdown", HLE_UTILITY_ATTENDED_SHUTDOWN_WORDS),
                ("netconf-teardown", 5)),
    "sharing": (("sharing-setup", 5), ("sharing-attended", 24),
                ("sharing-attended-shutdown", HLE_UTILITY_ATTENDED_SHUTDOWN_WORDS),
                ("sharing-teardown", 5)),
    "gamedata": (("gamedata-precheck", 5), ("gamedata-attended", 24),
                 ("gamedata-attended-shutdown", HLE_UTILITY_ATTENDED_SHUTDOWN_WORDS),
                 ("gamedata-cleanup", 23)),
}
for _kind, _test_id in (("netconf", "PSP-HLE-UTILITY-DIALOG-003"),
                        ("sharing", "PSP-HLE-UTILITY-DIALOG-004"),
                        ("gamedata", "PSP-HLE-UTILITY-DIALOG-005")):
    _register_campaign_probe(
        f"hle-utility-attended-{_kind}", _test_id,
        tuple(row for row, _ in HLE_UTILITY_ATTENDED_ROWS[_kind]),
        dict(HLE_UTILITY_ATTENDED_ROWS[_kind]),
    )
# hle-io-seek (162, probe_hle_measure.c): #1380's seeks on a flash0: file (64- and 32-bit), the
# sceIoIoctl file commands on a probe-owned ms0: file, two writes on descriptors opened without
# PSP_O_WRONLY, then the same ioctl seek on disc0:/UMD_DATA.BIN (last: the only calls that could
# wait on a drive). Every row is emitted on every run with a fixed word count; SKIP rows keep it.
HLE_IO_SEEK_ROWS = (
    ("io-seek-flash-open", 3),
    ("io-seek-flash-s64-set-neg1", 5), ("io-seek-flash-s64-set-past", 5),
    ("io-seek-flash-s64-end-plus16", 5), ("io-seek-flash-s64-end-minus-size1", 5),
    ("io-seek-flash-s64-set-2p32", 5), ("io-seek-flash-s64-set-ffffffff", 5),
    ("io-seek-flash-s32-set-neg1", 5), ("io-seek-flash-s32-set-past", 5),
    ("io-seek-flash-s32-end-plus16", 5), ("io-seek-flash-s32-end-minus-size1", 5),
    ("io-seek-flash-close", 1),
    ("io-seek-ms-setup", 4),
    ("io-seek-ms-ioctl-set-neg1", 3), ("io-seek-ms-ioctl-set-8", 3),
    ("io-seek-ms-ioctl-set-16", 3), ("io-seek-ms-ioctl-set-32", 3),
    ("io-seek-ms-ioctl-getpos", 5), ("io-seek-ms-ioctl-sector", 5),
    ("io-seek-ms-ioctl-startsector", 5), ("io-seek-ms-ioctl-size", 5),
    ("io-seek-ms-ioctl-read4", 5),
    ("io-seek-ms-write-rdonly", 4), ("io-seek-ms-write-rdonly-creat", 4),
    ("io-seek-ms-cleanup", 4),
    ("io-seek-umd-open", 2),
    ("io-seek-umd-ioctl-neg1", 6), ("io-seek-umd-ioctl-size", 6),
    ("io-seek-umd-ioctl-size1", 6),
    ("io-seek-umd-close", 1),
)
_register_campaign_probe(
    "hle-io-seek", "PSP-HLE-IO-SEEK-001", HLE_IO_SEEK_ROWS,
)
# hle-io-seek-edges (186, probe_hle_measure.c): #1380's cells hle-io-seek left open. flash0:
# SEEK_CUR seeks (64- and 32-bit), 64-bit SEEK_SET and SEEK_END past 0x100000000 and around the
# high-word boundaries, each from a position of 8; then on a probe-owned ms0: file the
# PSP_O_RDONLY | PSP_O_CREAT open with and without PSP_O_TRUNC or PSP_O_EXCL, and sceIoWriteAsync
# on a PSP_O_RDONLY descriptor with a bounded poll. No disc0: call. Every row is emitted on every
# run with a fixed word count; SKIP rows keep it.
HLE_IO_SEEK_EDGES_ROWS = (
    ("io-edge-flash-open", 3),
    ("io-edge-flash-s64-cur-neg9", 5), ("io-edge-flash-s64-cur-past16", 5),
    ("io-edge-flash-s64-cur-to-ffffffff", 5), ("io-edge-flash-s64-cur-to-2p32", 5),
    ("io-edge-flash-s32-cur-neg9", 5), ("io-edge-flash-s32-cur-past16", 5),
    ("io-edge-flash-s64-set-2p32-plus1", 5), ("io-edge-flash-s64-set-2p33", 5),
    ("io-edge-flash-s64-set-max", 5), ("io-edge-flash-s64-end-to-ffffffff", 5),
    ("io-edge-flash-s64-end-to-2p32", 5), ("io-edge-flash-s64-set-10000", 5),
    ("io-edge-flash-s64-set-7fffffff", 5), ("io-edge-flash-s64-set-80000000", 5),
    ("io-edge-flash-s64-set-fffffffe", 5),
    ("io-edge-flash-close", 1),
    ("io-edge-ms-setup", 4),
    ("io-edge-ms-rdonly-creat-write", 4), ("io-edge-ms-rdonly-creat-trunc", 4),
    ("io-edge-ms-rdonly-creat-excl", 4), ("io-edge-ms-write-async", 10),
    ("io-edge-ms-cleanup", 4),
)
_register_campaign_probe(
    "hle-io-seek-edges", "PSP-HLE-IO-SEEK-002", HLE_IO_SEEK_EDGES_ROWS,
)
# hle-io-open-cells (208, probe_hle_measure.c): #2811's cells the two cases above left open: ms0: and
# fatms0: open flags, seeks past 4 GiB off flash0:, sceIoIoctl forms, async writes on read-only
# descriptors, and flash0: async seeks and other fonts. Every row has a fixed word count.
HLE_IO_OPEN_SEEKS = (
    "s64-set-2p32", "s64-set-2p32-plus1", "s64-set-2p33", "s64-set-max", "s64-set-neg1",
    "s64-set-past16", "s64-cur-to-2p32", "s64-end-to-2p32", "s32-set-neg1", "s32-set-past16",
)
HLE_IO_OPEN_CELLS_ROWS = (
    ("io-open-ms-setup", 3),
    *((f"io-open-{name}", 6) for name in (
        "ms-creat-append-existing", "ms-creat-append-missing", "ms-creat-trunc-missing",
        "ms-creat-excl-existing", "ms-creat-excl-nodir", "ms-rdonly-trunc-existing",
        "ms-rdwr-trunc-append-existing", "fat-creat-existing", "fat-creat-missing",
        "fat-creat-append-existing", "fat-creat-append-missing", "fat-creat-trunc-existing",
        "fat-creat-trunc-missing", "fat-creat-excl-existing", "fat-creat-excl-missing",
        "fat-creat-excl-nodir", "fat-rdonly-trunc-existing")),
    *((f"io-seek-{device}-{name}", 5) for device in ("ms", "fat") for name in HLE_IO_OPEN_SEEKS),
    *((f"io-ioctl-ms-{name}", 5) for name in (
        "seek-cur", "seek-end", "seek-reserved1", "seek-in12", "seek-noin", "getpos-out2",
        "getpos-in4", "size-out4", "read-in4", "01020001", "01020002", "01d20001", "01f30003",
        "01f100a6", "pgd-key-plain", "pgd-offset-plain", "pgd-size-plain")),
    ("io-write-async-fat", 8),
    ("io-open-ms-cleanup", 3),
    *((f"io-flash-async-{name}", 8) for name in (
        "s64-set-16", "s64-set-past16", "s64-set-neg1", "s64-set-2p32", "s64-cur-neg9",
        "s64-end-plus16", "s32-set-16", "s32-set-past16", "s32-set-neg1")),
    *((f"io-flash-font-{name}", 8) for name in ("ltn8", "jpn0", "kr0")),
    ("io-host-setup", 1),
    *((f"io-seek-host-{name}", 5) for name in HLE_IO_OPEN_SEEKS),
    ("io-write-async-host", 8),
    ("io-host-cleanup", 1),
)
_register_campaign_probe(
    "hle-io-open-cells", "PSP-HLE-IO-OPEN-001", HLE_IO_OPEN_CELLS_ROWS,
)
# hle-io-names (212, probe_hle_measure.c): #5619 to #5622's Memory Stick cells on a probe-owned
# folder: renames, asynchronous opens, spellings of a path, sceIoChdir, sceIoGetstat, a folder's
# entries and sceIoChstat. Every row has a fixed word count.
HLE_IO_NAMES_RENAMES = (
    "io-rename-bare", "io-rename-path", "io-rename-other-dir", "io-rename-missing-dir",
    "io-rename-taken", "io-rename-taken-by-dir", "io-rename-taken-here-only", "io-rename-self",
    "io-rename-self-lower", "io-rename-missing", "io-rename-open", "io-rename-device",
    "io-rename-fatms",
)
HLE_IO_NAMES_ASYNCS = (
    "io-openasync-existing", "io-openasync-missing", "io-openasync-missing-dir", "io-openasync-dir",
    "io-openasync-excl", "io-openasync-device",
)
HLE_IO_NAMES_PATHS = (
    "io-path-plain", "io-path-dir-up", "io-path-missing-up", "io-path-file-up", "io-path-top-up",
    "io-path-top-up-twice", "io-path-dot", "io-path-slashes", "io-path-no-slash", "io-path-lower",
    "io-path-relative-up", "io-path-relative-dot-up", "io-path-rooted", "io-path-trailing-slash",
    "io-path-fatms-up",
)
HLE_IO_NAMES_ROWS = (
    ("io-names-setup", 4),
    *((row, 8) for row in HLE_IO_NAMES_RENAMES),
    *((row, 9) for row in HLE_IO_NAMES_ASYNCS),
    *((row, 3) for row in HLE_IO_NAMES_PATHS),
    *((f"io-chdir-{row}", 2) for row in ("up", "missing", "down", "missing-up", "file", "back")),
    *((f"io-stat-{row}", 10) for row in ("file", "dir", "dir-slash", "top", "top-no-slash")),
    *((f"io-list-{slot}", 6) for slot in range(4)),
    ("io-list-top", 3),
    ("io-chstat-mode-0444", 4),
    ("io-readonly-use", 4),
    *((f"io-chstat-{row}", 4) for row in ("mode-0777", "mode-typed", "attr-20", "attr-23", "attr-back",
                                          "size", "none", "missing", "times")),
    ("io-stat-times-set", 10),
    *((f"io-rename-{row}", 4) for row in ("dir", "dir-back", "dir-self")),
    ("io-names-cleanup", 4),
)
_register_campaign_probe("hle-io-names", "PSP-HLE-IO-NAMES-001", HLE_IO_NAMES_ROWS)
# hle-nickname-limit (164, probe_hle_measure.c): W-NET-1, read-only. The registry walk to the
# owner_name key (type and size only; no value call and no value bytes), then the system-parameter
# string with eight buffer lengths (the return only) and one summary row. Every row is emitted on
# every run with a fixed word count; a SKIP row keeps the shape.
HLE_NICKNAME_LENGTHS = (0x10, 0x11, 0x20, 0x21, 0x40, 0x41, 0x80, 0x81)
HLE_NICKNAME_ROWS = (
    ("reg-open-registry", 1), ("reg-config-open", 1), ("reg-system-guard", 5),
    ("reg-system-open", 1), ("reg-owner-name-info", 2), ("reg-close", 3),
    *((f"nick-len-0x{length:02x}", 1) for length in HLE_NICKNAME_LENGTHS),
    ("nick-len-summary", 5),
)
_register_campaign_probe(
    "hle-nickname-limit", "PSP-HLE-NICKNAME-001", HLE_NICKNAME_ROWS,
)

# io-umd-eof (137, probe_kernel_semantics.c): #1380 on the UMD, read-only: the drive state
# before and after; for two disc0: files (a = UMD_DATA.BIN, b = PSP_GAME/PARAM.SFO) the open
# and size, seeks past the end, reads past and across the end, negative seeks and seeks at and
# past 32 bits; for the raw umd0: device the last sector, seeks past it and reads at and across
# it. Every row is emitted on every run with a fixed word count (SKIP rows keep the shape).
IO_UMD_EOF_ROWS = (
    ("umd-eof-state-before", 2),
    ("umd-eof-a-open", 4), ("umd-eof-a-seek-past", 12), ("umd-eof-a-read-past", 10),
    ("umd-eof-a-seek-negative", 9), ("umd-eof-a-seek-wide", 10),
    ("umd-eof-b-open", 4), ("umd-eof-b-seek-past", 12), ("umd-eof-b-read-past", 10),
    ("umd-eof-b-seek-negative", 9), ("umd-eof-b-seek-wide", 10),
    ("umd-eof-raw-open", 3), ("umd-eof-raw-seek-past", 16), ("umd-eof-raw-read-end", 13),
    ("umd-eof-state-after", 2),
)
_register_campaign_probe(
    "io-umd-eof", "PSP-IO-EOF-002", IO_UMD_EOF_ROWS,
)

# safe-scalar (141, probe_kernel_semantics.c): #2640 cells src/rt stops at by name or answers
# from an emulator, with no device, dialog, GE or radio call and no handler installed:
# sceRtcCheckValid on a day of 0 or past the month (words: year, month, day, hour as passed),
# sceRtcGetDayOfWeek on a month of 0 or 13..24, a year of 0 or 10000 and a day past 1000000
# (words: year, month, day as passed), sceRtcGetTime_t before 1970, past 32 bits and with one
# field out of range (words: the two output words, preset to the sentinel), sceRtcTickAddYears
# from a tick past year 9999 (words: destination low and high, preset to the sentinel, and the
# year count), sceKernelGetThreadmanIdList for classes 9 and 10 (words: count, slots written),
# and sceKernelCreateTlspl with and without attribute 0x4000: every address is a difference
# from a block the probe allocated at the low or the high end of the partition's free space.
# tls-fragmentation, the first TLS row, is the partition's total free size minus its largest
# free block before anything is allocated: 0 when the free memory is one run. Only then do the
# tls-place rows read as "0x100 means nothing new at that end"; otherwise the tls-addr rows
# decide where a pool lies.
# Every row is emitted on every run with a fixed word count (SKIP rows keep the shape).
SAFE_SCALAR_ROWS = (
    ("rtc-valid-day-0", 4), ("rtc-valid-feb-29-2023", 4), ("rtc-valid-feb-29-1900", 4),
    ("rtc-valid-feb-30-2024", 4), ("rtc-valid-feb-31-2024", 4), ("rtc-valid-apr-31-2024", 4),
    ("rtc-valid-day-0-hour-24", 4),
    ("rtc-dow-month-0", 3), ("rtc-dow-month-13", 3), ("rtc-dow-month-13-again", 3),
    ("rtc-dow-month-14", 3), ("rtc-dow-month-24", 3), ("rtc-dow-year-0", 3),
    ("rtc-dow-year-10000", 3), ("rtc-dow-day-1000001", 3), ("rtc-dow-day-max", 3),
    ("rtc-time-1969", 2), ("rtc-time-1601", 2), ("rtc-time-2106-past", 2), ("rtc-time-9999", 2),
    ("rtc-time-month-0", 2), ("rtc-time-month-13", 2), ("rtc-time-day-0", 2),
    ("rtc-time-day-32", 2), ("rtc-time-feb-30", 2), ("rtc-time-hour-24", 2),
    ("rtc-time-second-60", 2),
    ("rtc-addyears-y10000-plus-0", 3), ("rtc-addyears-y10000-plus-1", 3),
    ("rtc-addyears-y10000-minus-1", 3), ("rtc-addyears-y10001-minus-2", 3),
    ("tmid-9-list", 2), ("tmid-10-list", 2),
    ("tls-fragmentation", 1),
    ("tls-brackets", 7), ("tls-create-normal", 2), ("tls-place-normal", 6), ("tls-addr-normal", 6),
    ("tls-status-normal", 8), ("tls-create-high", 2), ("tls-place-high", 6), ("tls-addr-high", 6),
    ("tls-status-high", 8), ("tls-create-high-2", 2), ("tls-addr-high-2", 6), ("tls-thread", 6),
    ("tls-free", 3), ("tls-delete", 3), ("tls-cleanup", 4),
)
_register_campaign_probe(
    "safe-scalar", "PSP-SAFE-SCALAR-001", SAFE_SCALAR_ROWS,
)

# Case 313. Each output has one extra guard word. CheckValid returns only a status.
_register_campaign_probe("rtc-zero", "PSP-RTC-ZERO-001", (
    ("rtc-time-zero", 2), ("rtc-time-zero-year", 2), ("rtc-time-year-one", 2), ("rtc-time-zero-hms", 2),
    ("rtc-time64-zero", 3), ("rtc-tick-zero", 3), ("rtc-valid-zero", 0), ("rtc-dos-zero", 2),
))

# memory-edge (138, probe_memory_edge.c, fixture mem_edge.h): the #303 invalid-tail and
# boundary cells and #1380's sceIoRead into a boundary buffer. Three measurement rows, then for
# each of three placements (the last bytes of user RAM, the first bytes of user RAM, the last
# bytes of VRAM) a placement row and 21 call cells (three APIs by four deltas on the reading
# side, three APIs by three deltas on the writing side), then three always-SKIP rows. Every row
# is emitted on every run with a fixed word count: a cell that is not run is a SKIP record.
MEMORY_EDGE_PLACES = ("ramtail", "ramhead", "vramtail")
MEMORY_EDGE_APIS = ("io", "memcpy", "try")
MEMORY_EDGE_SRC_DELTAS = (0, 1, 4, 0x1000)
MEMORY_EDGE_DST_DELTAS = (0, 1, 4)
MEMORY_EDGE_CELL_WORDS = 12


def _memory_edge_rows() -> tuple[tuple[str, int], ...]:
    rows: list[tuple[str, int]] = [("edge-ram-hi", 8), ("edge-ram-lo", 8), ("edge-data", 3)]
    for place in MEMORY_EDGE_PLACES:
        if place == "vramtail":
            rows.append(("edge-vram", 4))
        rows.append((f"edge-place-{place}", 8))
        for side, deltas in (("src", MEMORY_EDGE_SRC_DELTAS), ("dst", MEMORY_EDGE_DST_DELTAS)):
            for api in MEMORY_EDGE_APIS:
                for delta in deltas:
                    rows.append((f"me-{place}-{api}-{side}-{delta:04x}", MEMORY_EDGE_CELL_WORDS))
    for name in ("me-cpu-store-edge", "me-cpu-load-edge", "me-scratch-io", "me-scratch-cross"):
        rows.append((name, MEMORY_EDGE_CELL_WORDS))
    return tuple(rows)


MEMORY_EDGE_ROWS = _memory_edge_rows()
_register_campaign_probe(
    "memory-edge", "PSP-MEMEDGE-001", MEMORY_EDGE_ROWS,
)

# vfpu-forms2 (121, probe_hle_issues.c): the second #326 batch of VFPU forms, two passes. Every
# row is emitted on every run, so the stream is fixed-shape. Per pass: vrnds.s over 24 seed
# words from two RCX states (rnds-p<pass>-<i>-<a|b>, 25 words), vrndi, vrndf1 and vrndf2 at
# .p, .t and .q from eight RCX states (<wrndi|wrndf1|wrndf2>-p<pass>-<p|t|q>-<k>, 20 words),
# vf2h.p and vf2h.q over 28 operand quads and vc2i.s over 10 byte words, each under no S
# prefix and the two TN_PFX forms (f2h-p<pass>-<p|q>-<i>-<pfx> and c2i-p<pass>-<i>-<pfx>, 13
# words).
VFPU_FORMS2_SEEDS = 24
VFPU_FORMS2_SEED_STATES = ("a", "b")
VFPU_FORMS2_DRAW_STEMS = ("wrndi", "wrndf1", "wrndf2")
VFPU_FORMS2_DRAW_SIZES = ("p", "t", "q")
VFPU_FORMS2_DRAW_STATES = 8
VFPU_FORMS2_F2H_SIZES = ("p", "q")
VFPU_FORMS2_F2H_QUADS = 28
VFPU_FORMS2_C2I_OPERANDS = 10
VFPU_FORMS2_PREFIXES = ("none", "p1", "p2")
VFPU_FORMS2_PASSES = 2
VFPU_FORMS2_SEED_WORDS = 25
VFPU_FORMS2_DRAW_WORDS = 20
VFPU_FORMS2_CELL_WORDS = 13


def _vfpu_forms2_pass_cases(p: int) -> tuple[str, ...]:
    rnds = tuple(f"rnds-p{p}-{i}-{s}" for i in range(VFPU_FORMS2_SEEDS)
                 for s in VFPU_FORMS2_SEED_STATES)
    draws = tuple(f"{stem}-p{p}-{size}-{k}" for stem in VFPU_FORMS2_DRAW_STEMS
                  for size in VFPU_FORMS2_DRAW_SIZES for k in range(VFPU_FORMS2_DRAW_STATES))
    f2h = tuple(f"f2h-p{p}-{size}-{i}-{x}" for size in VFPU_FORMS2_F2H_SIZES
                for i in range(VFPU_FORMS2_F2H_QUADS) for x in VFPU_FORMS2_PREFIXES)
    c2i = tuple(f"c2i-p{p}-{i}-{x}" for i in range(VFPU_FORMS2_C2I_OPERANDS)
                for x in VFPU_FORMS2_PREFIXES)
    return rnds + draws + f2h + c2i


VFPU_FORMS2_CASES = tuple(case for p in range(VFPU_FORMS2_PASSES)
                          for case in _vfpu_forms2_pass_cases(p))
_register_campaign_probe(
    "vfpu-forms2", "PSP-VFPU-FORMS2-001", {case: (VFPU_FORMS2_SEED_WORDS if case.startswith("rnds-")
            else VFPU_FORMS2_DRAW_WORDS if case.startswith("wrnd")
            else VFPU_FORMS2_CELL_WORDS) for case in VFPU_FORMS2_CASES},
)

# vfpu-unmodeled (163, probe_hle_issues.c): the #326 VFPU forms the runtime refuses as unmodeled,
# two passes, register-only. Every row is emitted on every run, so the stream is fixed-shape; a
# refused form that raises an exception stops the launch (POWER RISK) and leaves a short stream.
# Per pass, in the order the probe runs them: six VFPU9 width forms over two operand sets, each
# under no S prefix and negate-all (<stem>-p<pass>-<set>-<none|p1>, 29 words); vcrs.s/.p/.q over
# two operand sets (<stem>-p<pass>-<set>, 29 words); four vcmov imm3 7 words under VFPU_CC 0x00,
# 0x3f and 0x15 over two operand sets (cmov<k>-p<pass>-cc<hh>-<set>, 29 words); and the three
# control-255 cells (mfvc255, mtvc255-zero, mtvc255-val, 33 words).
VFPU_UNMODELED_WIDE_STEMS = ("vsgn-q", "vt4444-p", "vt4444-t", "vbfy1-s", "vbfy1-t", "vbfy2-p")
VFPU_UNMODELED_VCRS_STEMS = ("vcrs-s", "vcrs-p", "vcrs-q")
VFPU_UNMODELED_CMOV_WORDS = 4
VFPU_UNMODELED_CMOV_CCS = ("cc00", "cc3f", "cc15")
VFPU_UNMODELED_CTL_STEMS = ("mfvc255", "mtvc255-zero", "mtvc255-val")
VFPU_UNMODELED_SETS = 2
VFPU_UNMODELED_PREFIXES = ("none", "p1")
VFPU_UNMODELED_PASSES = 2
VFPU_UNMODELED_IMAGE_WORDS = 29
VFPU_UNMODELED_CTL_WORDS = 33


def _vfpu_unmodeled_pass_cases(p: int) -> tuple[str, ...]:
    wide = tuple(f"{stem}-p{p}-{i}-{x}" for stem in VFPU_UNMODELED_WIDE_STEMS
                 for i in range(VFPU_UNMODELED_SETS) for x in VFPU_UNMODELED_PREFIXES)
    vcrs = tuple(f"{stem}-p{p}-{i}" for stem in VFPU_UNMODELED_VCRS_STEMS
                 for i in range(VFPU_UNMODELED_SETS))
    cmov = tuple(f"cmov{k}-p{p}-{cc}-{i}" for k in range(VFPU_UNMODELED_CMOV_WORDS)
                 for cc in VFPU_UNMODELED_CMOV_CCS for i in range(VFPU_UNMODELED_SETS))
    ctl = tuple(f"{stem}-p{p}" for stem in VFPU_UNMODELED_CTL_STEMS)
    return wide + vcrs + cmov + ctl


VFPU_UNMODELED_CASES = tuple(case for p in range(VFPU_UNMODELED_PASSES)
                             for case in _vfpu_unmodeled_pass_cases(p))
_register_campaign_probe(
    "vfpu-unmodeled", "PSP-VFPU-UNMODELED-001", {case: (VFPU_UNMODELED_CTL_WORDS if case.startswith(("mfvc255", "mtvc255"))
            else VFPU_UNMODELED_IMAGE_WORDS) for case in VFPU_UNMODELED_CASES},
)

# vfpu-quad-wb (165, probe_hle_issues.c): #326 lv.q/sv.q with the write-back flag, two passes,
# one buffer. Every row is emitted on every run, so the stream is fixed-shape; an exception stops
# the launch (POWER RISK) and leaves a short stream. Per pass: lvq-wb-<off>-p<pass> for the four
# offsets (14 words), then svq-wb-<off>-p<pass> (14 words), then svq-wb-run-p<pass> (39 words).
VFPU_QUAD_WB_OFFSETS = ("o0", "o16", "o32", "om16")
VFPU_QUAD_WB_PASSES = 2
VFPU_QUAD_WB_FORM_WORDS = 14
VFPU_QUAD_WB_RUN_WORDS = 39


def _vfpu_quad_wb_pass_cases(p: int) -> tuple[str, ...]:
    forms = tuple(f"{kind}-wb-{off}-p{p}" for kind in ("lvq", "svq")
                  for off in VFPU_QUAD_WB_OFFSETS)
    return forms + (f"svq-wb-run-p{p}",)


VFPU_QUAD_WB_CASES = tuple(case for p in range(VFPU_QUAD_WB_PASSES)
                           for case in _vfpu_quad_wb_pass_cases(p))
_register_campaign_probe(
    "vfpu-quad-wb", "PSP-VFPU-QUADWB-001", {case: (VFPU_QUAD_WB_RUN_WORDS if "-run-" in case else VFPU_QUAD_WB_FORM_WORDS)
     for case in VFPU_QUAD_WB_CASES},
)

# vfpu-convert (170, probe_hle_issues.c): the #326 VFPU float/integer conversions, two passes,
# register-only. Every row is emitted on every run, so the stream is fixed-shape. Per pass, in the
# order the probe runs them: one group per form (<stem> below), three operand images per form
# (<stem>-p<pass>-<image>, 8 words: C200 then C210 after the conversion words).
VFPU_CONVERT_STEMS = (
    tuple(f"vf2iz-{w}-sc{s}" for w in "sq" for s in (0, 1, 8, 15, 16, 23, 30, 31))
    + tuple(f"{op}-s-sc{s}" for op in ("vf2in", "vf2iu", "vf2id") for s in (0, 8))
    + tuple(f"vi2f-{w}-sc{s}" for w in "sptq" for s in (0, 8, 31))
    + tuple(f"{op}-q" for op in ("vi2s", "vi2us", "vi2c", "vi2uc"))
)
VFPU_CONVERT_IMAGES = 3
VFPU_CONVERT_PASSES = 2
VFPU_CONVERT_WORDS = 8
VFPU_CONVERT_CASES = tuple(
    f"{stem}-p{p}-{i}" for p in range(VFPU_CONVERT_PASSES) for stem in VFPU_CONVERT_STEMS
    for i in range(VFPU_CONVERT_IMAGES))
_register_campaign_probe(
    "vfpu-convert", "PSP-VFPU-CONVERT-001", {case: VFPU_CONVERT_WORDS for case in VFPU_CONVERT_CASES},
)

# vfpu-cc-cmov (169, probe_hle_issues.c): the #326 VFPU condition-code and conditional-move cells,
# two passes, register-only. Every row is emitted on every run, so the stream is fixed-shape. Per
# pass, in the order the probe runs them: vcmp conditions 0-15 at .s/.q
# (vcmp-c<hh>-<s|q>-p<pass>, 58 words), vcmovt then vcmovf imm3 0-6 at .s/.p/.q
# (vcmov<t|f><imm>-<s|p|q>-p<pass>, 54 words), then cc-initial (1 word) and cc-roundtrip (12 words).
VFPU_CC_CMOV_PASSES = 2
VFPU_CC_CMOV_CMP_WORDS = 58
VFPU_CC_CMOV_CMOV_WORDS = 54
VFPU_CC_CMOV_ROUNDTRIP_WORDS = 12


def _vfpu_cc_cmov_pass_cases(p: int) -> tuple[str, ...]:
    cmp_cases = tuple(f"vcmp-c{c:02x}-{w}-p{p}" for c in range(16) for w in "sq")
    cmov = tuple(f"vcmov{f}{imm}-{w}-p{p}" for f in "tf" for imm in range(7) for w in "spq")
    return cmp_cases + cmov + (f"cc-initial-p{p}", f"cc-roundtrip-p{p}")


VFPU_CC_CMOV_CASES = tuple(case for p in range(VFPU_CC_CMOV_PASSES)
                           for case in _vfpu_cc_cmov_pass_cases(p))
_register_campaign_probe(
    "vfpu-cc-cmov", "PSP-VFPU-CCCMOV-001", {case: (VFPU_CC_CMOV_CMP_WORDS if case.startswith("vcmp-")
            else VFPU_CC_CMOV_CMOV_WORDS if case.startswith("vcmov")
            else 1 if case.startswith("cc-initial")
            else VFPU_CC_CMOV_ROUNDTRIP_WORDS) for case in VFPU_CC_CMOV_CASES},
)

# vfpu-vus2i (171, probe_hle_issues.c): the #326 vus2i/vs2i, vsgn and vflush cells, two passes,
# register-only. Every row is emitted on every run, so the stream is fixed-shape. Per pass, in the
# order the probe runs them: one group per form (<stem>-p<pass>-<index>, 8 words: C200 then C000
# after the words); the vus2i/vs2i forms carry twelve source-word records, vsgn three float images,
# the vflush forms one record each.
VFPU_VUS2I_FORMS = (
    ("vus2i-s", 12), ("vus2i-p", 12), ("vs2i-s", 12), ("vs2i-p", 12),
    ("vsgn-p", 3), ("vsgn-t", 3), ("vsgn-q", 3),
    ("vflush-vmov", 1), ("vflush-vadd", 1), ("vflush-ctrl", 1),
)
VFPU_VUS2I_PASSES = 2
VFPU_VUS2I_WORDS = 8
VFPU_VUS2I_CASES = tuple(
    f"{stem}-p{p}-{i}" for p in range(VFPU_VUS2I_PASSES) for stem, count in VFPU_VUS2I_FORMS
    for i in range(count))
_register_campaign_probe(
    "vfpu-vus2i", "PSP-VFPU-VUS2I-001", {case: VFPU_VUS2I_WORDS for case in VFPU_VUS2I_CASES},
)

# vfpu-basic-arith (168, probe_hle_issues.c): the #326 basic VFPU arithmetic forms, two passes,
# register-only, over 20 operand classes. Every row is emitted on every run, so the stream is
# fixed-shape. Per pass, in the order the probe runs them: vadd, vsub, vmul, vmin and vmax at
# .s/.p/.t/.q (7 records each form, <stem>-p<pass>-<rec>: the 400 ordered operand pairs, 60 per
# record, n lanes per execution, the last execution padded with the record's final pair); vscl.p
# and vscl.q (7 records, 3 scalars each); vdiv.s (7 records); vmov, vabs, vneg at .s/.p/.q (one
# 20-word record each, <stem>-p<pass>); vzero, vone at .s/.p/.q and vidt.p/.q (one 4-word
# record each). vidt.s (a form the assembler refuses; it may raise an exception, POWER RISK)
# runs after both passes, once per pass.
VFPU_BASIC_ARITH_OPERANDS = 20
VFPU_BASIC_ARITH_PAIRS = VFPU_BASIC_ARITH_OPERANDS ** 2
VFPU_BASIC_ARITH_PAIRS_PER_RECORD = 60
VFPU_BASIC_ARITH_RECORDS = 7
VFPU_BASIC_ARITH_SCALARS_PER_RECORD = 3
VFPU_BASIC_ARITH_PASSES = 2
VFPU_BASIC_ARITH_BINARY_OPS = ("vadd", "vsub", "vmul", "vmin", "vmax")
VFPU_BASIC_ARITH_BINARY_SIZES = (("s", 1), ("p", 2), ("t", 3), ("q", 4))
VFPU_BASIC_ARITH_SCALE_SIZES = (("p", 2), ("q", 4))
VFPU_BASIC_ARITH_UNARY_OPS = ("vmov", "vabs", "vneg")
VFPU_BASIC_ARITH_UNARY_SIZES = (("s", 1), ("p", 2), ("q", 4))
VFPU_BASIC_ARITH_CONST_STEMS = ("vzero-s", "vzero-p", "vzero-q", "vone-s", "vone-p", "vone-q",
                                "vidt-p", "vidt-q")
VFPU_BASIC_ARITH_CONST_WORDS = 4
VFPU_BASIC_ARITH_UNARY_WORDS = 20


def _vfpu_basic_arith_binary_words(lanes: int, rec: int) -> int:
    length = min(VFPU_BASIC_ARITH_PAIRS_PER_RECORD,
                 VFPU_BASIC_ARITH_PAIRS - rec * VFPU_BASIC_ARITH_PAIRS_PER_RECORD)
    return -(-length // lanes) * lanes


def _vfpu_basic_arith_scale_words(rec: int) -> int:
    scalars = min(VFPU_BASIC_ARITH_SCALARS_PER_RECORD,
                  VFPU_BASIC_ARITH_OPERANDS - rec * VFPU_BASIC_ARITH_SCALARS_PER_RECORD)
    return scalars * VFPU_BASIC_ARITH_OPERANDS


def _vfpu_basic_arith_pass_counts(p: int) -> list[tuple[str, int]]:
    rows: list[tuple[str, int]] = []
    for op in VFPU_BASIC_ARITH_BINARY_OPS:
        for size, lanes in VFPU_BASIC_ARITH_BINARY_SIZES:
            for rec in range(VFPU_BASIC_ARITH_RECORDS):
                rows.append((f"{op}-{size}-p{p}-{rec}", _vfpu_basic_arith_binary_words(lanes, rec)))
    for size, _lanes in VFPU_BASIC_ARITH_SCALE_SIZES:
        for rec in range(VFPU_BASIC_ARITH_RECORDS):
            rows.append((f"vscl-{size}-p{p}-{rec}", _vfpu_basic_arith_scale_words(rec)))
    for rec in range(VFPU_BASIC_ARITH_RECORDS):
        rows.append((f"vdiv-s-p{p}-{rec}", _vfpu_basic_arith_binary_words(1, rec)))
    for op in VFPU_BASIC_ARITH_UNARY_OPS:
        for size, _lanes in VFPU_BASIC_ARITH_UNARY_SIZES:
            rows.append((f"{op}-{size}-p{p}", VFPU_BASIC_ARITH_UNARY_WORDS))
    for stem in VFPU_BASIC_ARITH_CONST_STEMS:
        rows.append((f"{stem}-p{p}", VFPU_BASIC_ARITH_CONST_WORDS))
    return rows


VFPU_BASIC_ARITH_ROWS = tuple(
    [row for p in range(VFPU_BASIC_ARITH_PASSES) for row in _vfpu_basic_arith_pass_counts(p)]
    + [(f"vidt-s-p{p}", VFPU_BASIC_ARITH_CONST_WORDS) for p in range(VFPU_BASIC_ARITH_PASSES)])
VFPU_BASIC_ARITH_CASES = tuple(case for case, _count in VFPU_BASIC_ARITH_ROWS)
_register_campaign_probe(
    "vfpu-basic-arith", "PSP-VFPU-BASICARITH-001", VFPU_BASIC_ARITH_ROWS,
)

# vfpu-wide-dot-matrix (173, probe_hle_issues.c): the #326 wide dot-product and matrix VFPU forms,
# two passes, register-only. Every row is emitted on every run, so the stream is fixed-shape. Per
# pass, in the order the probe runs them, each form is a run of cells packed into records of at
# most 80 words; a cell is its recorded source image words followed by its destination words.
# A form with one record is <stem>-p<pass>, else <stem>-p<pass>-<record>.
VFPU_WIDE_DOT_PASSES = 2
VFPU_WIDE_DOT_MAX_WORDS = 80
#: (stem, source words per cell, destination words per cell, cells).
VFPU_WIDE_DOT_FORMS = (
    ("vdot-p", 4, 1, 33), ("vdot-q", 8, 1, 73), ("vhdp-q", 8, 1, 73), ("vcrsp-t", 6, 3, 57),
    ("vqmul-q", 8, 4, 73), ("vtfm-q", 20, 4, 73), ("vhtfm-q", 19, 4, 65),
    ("vmmul-q", 32, 16, 73), ("vmmul-qt", 32, 16, 1), ("vmscl-q", 17, 16, 17),
    ("vmzero-q", 0, 16, 1), ("vmidt-q", 0, 16, 1), ("vmone-q", 0, 16, 1),
    ("vmmov-q", 16, 16, 9), ("vrot-q", 1, 4, 16),
)


def _vfpu_wide_dot_pass_rows(p: int) -> list[tuple[str, int]]:
    rows: list[tuple[str, int]] = []
    for stem, nin, nout, cells in VFPU_WIDE_DOT_FORMS:
        width = nin + nout
        per = VFPU_WIDE_DOT_MAX_WORDS // width
        records = -(-cells // per)
        for rec in range(records):
            count = min(per, cells - rec * per)
            name = f"{stem}-p{p}" if records == 1 else f"{stem}-p{p}-{rec}"
            rows.append((name, count * width))
    return rows


VFPU_WIDE_DOT_ROWS = tuple(
    row for p in range(VFPU_WIDE_DOT_PASSES) for row in _vfpu_wide_dot_pass_rows(p))
VFPU_WIDE_DOT_CASES = tuple(case for case, _count in VFPU_WIDE_DOT_ROWS)
_register_campaign_probe(
    "vfpu-wide-dot-matrix", "PSP-VFPU-WIDEDOT-001", VFPU_WIDE_DOT_ROWS,
)


# vfpu-mfv-mtv (174, probe_hle_issues.c): the #326 mtv.s/mfv.s word round trip, two passes,
# register-only. Per pass: mtv-mfv-p<pass> (result = the mtv S000 word, 17 read-back words) and
# mtv-mfv2-p<pass> (the mtv S733 word, 17 read-back words).
VFPU_MFV_MTV_WORDS = 17
VFPU_MFV_MTV_ROWS = tuple((f"{stem}-p{p}", VFPU_MFV_MTV_WORDS)
                          for p in range(2) for stem in ("mtv-mfv", "mtv-mfv2"))
VFPU_MFV_MTV_CASES = tuple(case for case, _count in VFPU_MFV_MTV_ROWS)
_register_campaign_probe(
    "vfpu-mfv-mtv", "PSP-VFPU-MFVMTV-001", VFPU_MFV_MTV_ROWS,
)


# vfpu-constants (175, probe_hle_issues.c): the #326 vcst.s/vcst.q constants, two passes, register-only.
# Per pass: vcst-s-p<pass> (indices 0-19, 20 words + a guard word) and vcst-q-p<pass> (80 words +
# a guard word); after both passes, vcst-s-res-p<pass> (indices 20-31, 12 words + a guard word)
# and vcst-q-res-p<pass> (48 words + a guard word), p0 .s, p0 .q, p1 .s, p1 .q. The reserved
# indices may raise an exception (POWER RISK).
VFPU_CONSTANTS_ROWS = tuple(
    [(f"vcst-{size}-p{p}", lanes * 20 + 1) for p in range(2) for size, lanes in (("s", 1), ("q", 4))]
    + [(f"vcst-{size}-res-p{p}", lanes * 12 + 1)
       for p in range(2) for size, lanes in (("s", 1), ("q", 4))])
VFPU_CONSTANTS_CASES = tuple(case for case, _count in VFPU_CONSTANTS_ROWS)
_register_campaign_probe(
    "vfpu-constants", "PSP-VFPU-CONSTANTS-001", VFPU_CONSTANTS_ROWS,
)


# vfpu-round-sep (176, probe_hle_issues.c): the #326 rounding separation of vdot.q, vmscl.q, vmul.s,
# vadd.s and vsub.s, two passes, register-only. Every row is emitted on every run, so the stream is
# fixed-shape. Per pass, in the order the probe runs them, each form is a run of cells packed into
# records of at most 80 words; a cell is its recorded source image words followed by its destination
# words. A form with one record is <stem>-p<pass>, else <stem>-p<pass>-<record>.
VFPU_ROUND_SEP_PASSES = 2
VFPU_ROUND_SEP_MAX_WORDS = 80
#: (stem, source words per cell, destination words per cell, cells).
VFPU_ROUND_SEP_FORMS = (
    ("vdot-rs", 8, 1, 7), ("vmscl-rs", 17, 16, 6), ("vmul-rs", 2, 1, 4),
    ("vadd-rs", 2, 1, 3), ("vsub-rs", 2, 1, 1),
)


def _vfpu_round_sep_pass_rows(p: int) -> list[tuple[str, int]]:
    rows: list[tuple[str, int]] = []
    for stem, nin, nout, cells in VFPU_ROUND_SEP_FORMS:
        width = nin + nout
        per = VFPU_ROUND_SEP_MAX_WORDS // width
        records = -(-cells // per)
        for rec in range(records):
            count = min(per, cells - rec * per)
            name = f"{stem}-p{p}" if records == 1 else f"{stem}-p{p}-{rec}"
            rows.append((name, count * width))
    return rows


VFPU_ROUND_SEP_ROWS = tuple(
    row for p in range(VFPU_ROUND_SEP_PASSES) for row in _vfpu_round_sep_pass_rows(p))
VFPU_ROUND_SEP_CASES = tuple(case for case, _count in VFPU_ROUND_SEP_ROWS)
_register_campaign_probe(
    "vfpu-round-sep", "PSP-VFPU-ROUNDSEP-001", VFPU_ROUND_SEP_ROWS,
)


# vfpu-prefix-state (182, probe_hle_issues.c): the #326 VFPU prefix state, two passes,
# register-only. Every row is emitted on every run, so the stream is fixed-shape. Per pass p, in
# run order: operands-p<p> (the three operand sets, 24 words); <pfxs|pfxt|pfxd>-<form>-<k>-p<p>
# (the instruction word, then C200 lanes 0-3 for each operand set, 13 words); life-<cell>-p<p>
# (PFXS/PFXT/PFXD before, between and after, S200, S201: 11 words); vfim-<d>-p<p> (8 immediates x
# word and S200, 16 words) and viim-<d>-p<p> (5 x 2, 10 words) for each pending vpfxd d.
VFPU_PREFIX_STATE_SFORMS = ("vadd-q", "vmul-q", "vdot-q", "vmin-q", "vmov-q")
VFPU_PREFIX_STATE_DFORMS = ("vadd-q", "vmov-q", "vneg-q", "vzero-q", "vidt-q")
VFPU_PREFIX_STATE_ARITH = tuple(
    [f"pfxs-{form}-{k}" for form in VFPU_PREFIX_STATE_SFORMS for k in range(6)]
    + [f"pfxt-{form}-{k}" for form in VFPU_PREFIX_STATE_SFORMS for k in range(5)]
    + [f"pfxd-{form}-{k}" for form in VFPU_PREFIX_STATE_DFORMS for k in range(4)])
VFPU_PREFIX_STATE_LIFE = (
    "s-direct", "s-vnop", "s-vsync", "s-vflush", "s-branch", "s-adds", "s-mtv", "s-mfv", "s-lvq",
    "s-vpfxt", "s-mfvc", "d-direct", "d-vnop", "d-vsync", "d-vflush",
)
VFPU_PREFIX_STATE_IMMD = ("none", "sat01", "sat11", "mask")
VFPU_PREFIX_STATE_ROWS = tuple(
    row for p in range(2) for row in (
        [(f"operands-p{p}", 24)]
        + [(f"{cell}-p{p}", 13) for cell in VFPU_PREFIX_STATE_ARITH]
        + [(f"life-{cell}-p{p}", 11) for cell in VFPU_PREFIX_STATE_LIFE]
        + [(f"vfim-{d}-p{p}", 16) for d in VFPU_PREFIX_STATE_IMMD]
        + [(f"viim-{d}-p{p}", 10) for d in VFPU_PREFIX_STATE_IMMD]))
VFPU_PREFIX_STATE_CASES = tuple(case for case, _count in VFPU_PREFIX_STATE_ROWS)
_register_campaign_probe(
    "vfpu-prefix-state", "PSP-VFPU-PREFIX-001", VFPU_PREFIX_STATE_ROWS,
)


# vfpu-wider-ops (183, probe_hle_issues.c): the #326 wider VFPU forms, two passes, register-only.
# Every row is emitted on every run, so the stream is fixed-shape. Per pass p, in run order:
# <vdiv>-p<p>-<rec> (two records of 50 lane-packed pairs, ceil(50 / n) * n destination words);
# <form>-p<p> for the transcendental-corpus forms (ceil(20 / n) * n words); then each cell form:
# <form>-c<cell>-p<p> for a four-cell form, <form>-p<p> for a one-cell form (source words, then
# destination words).
VFPU_WIDER_OPS_DIV = (("vdiv-p", 2), ("vdiv-t", 3), ("vdiv-q", 4))
VFPU_WIDER_OPS_UNARY = (
    ("vsin-p", 2), ("vsin-t", 3), ("vsin-q", 4), ("vcos-p", 2), ("vcos-t", 3), ("vcos-q", 4),
    ("vrcp-p", 2), ("vrcp-t", 3), ("vrcp-q", 4), ("vrsq-q", 4), ("vsqrt-q", 4), ("vocp-s", 1),
    ("vocp-q", 4),
)
#: (stem, source words, destination words, cells).
VFPU_WIDER_OPS_CELL_FORMS = (
    ("vdot-t", 6, 4, 4),
    ("vhdp-p", 4, 4, 4),
    ("vhdp-t", 6, 4, 4),
    ("vscl-t", 4, 4, 4),
    ("vcrs-t", 6, 4, 4),
    ("vmmul-p", 8, 16, 4),
    ("vmmul-t", 18, 16, 4),
    ("vtfm2-p", 6, 4, 4),
    ("vtfm3-t", 12, 4, 4),
    ("vhtfm2-p", 5, 4, 4),
    ("vhtfm3-t", 11, 4, 4),
    ("vmscl-p", 5, 16, 4),
    ("vmscl-t", 10, 16, 4),
    ("vmmov-p", 4, 16, 4),
    ("vmmov-t", 9, 16, 4),
    ("vmidt-p", 0, 16, 1),
    ("vmidt-t", 0, 16, 1),
    ("vmzero-p", 0, 16, 1),
    ("vmzero-t", 0, 16, 1),
    ("vmone-p", 0, 16, 1),
    ("vmone-t", 0, 16, 1),
    ("vidt-q-c200", 0, 16, 1),
    ("vidt-q-c210", 0, 16, 1),
    ("vidt-q-c220", 0, 16, 1),
    ("vidt-q-c230", 0, 16, 1),
    ("vidt-q-r200", 0, 16, 1),
    ("vidt-q-r201", 0, 16, 1),
    ("vidt-q-r202", 0, 16, 1),
    ("vidt-q-r203", 0, 16, 1),
    ("vidt-p-c200", 0, 16, 1),
    ("vidt-p-c202", 0, 16, 1),
    ("vidt-p-c210", 0, 16, 1),
    ("vidt-p-c212", 0, 16, 1),
    ("vidt-p-c220", 0, 16, 1),
    ("vidt-p-c222", 0, 16, 1),
    ("vidt-p-c230", 0, 16, 1),
    ("vidt-p-c232", 0, 16, 1),
    ("vidt-p-r200", 0, 16, 1),
    ("vidt-p-r201", 0, 16, 1),
    ("vidt-p-r202", 0, 16, 1),
    ("vidt-p-r203", 0, 16, 1),
    ("vidt-p-r220", 0, 16, 1),
    ("vidt-p-r221", 0, 16, 1),
    ("vidt-p-r222", 0, 16, 1),
    ("vidt-p-r223", 0, 16, 1),
    ("vzero-t", 0, 4, 1),
    ("vone-t", 0, 4, 1),
)


def _vfpu_wider_ops_pass_rows(p: int) -> list[tuple[str, int]]:
    rows: list[tuple[str, int]] = []
    for stem, lanes in VFPU_WIDER_OPS_DIV:
        rows.extend((f"{stem}-p{p}-{rec}", -(-50 // lanes) * lanes) for rec in range(2))
    for stem, lanes in VFPU_WIDER_OPS_UNARY:
        rows.append((f"{stem}-p{p}", -(-20 // lanes) * lanes))
    for stem, nsrc, ndst, cells in VFPU_WIDER_OPS_CELL_FORMS:
        if cells == 1:
            rows.append((f"{stem}-p{p}", nsrc + ndst))
        else:
            rows.extend((f"{stem}-c{cell}-p{p}", nsrc + ndst) for cell in range(cells))
    return rows


VFPU_WIDER_OPS_ROWS = tuple(row for p in range(2) for row in _vfpu_wider_ops_pass_rows(p))
VFPU_WIDER_OPS_CASES = tuple(case for case, _count in VFPU_WIDER_OPS_ROWS)
_register_campaign_probe(
    "vfpu-wider-ops", "PSP-VFPU-WIDEROPS-001", VFPU_WIDER_OPS_ROWS,
)


# vfpu-reserved-widths (184, probe_hle_issues.c): the #326 vus2i/vs2i words at the reserved
# widths .t and .q, two passes, register-only, every word hand-encoded (psp-as refuses them).
# Per pass: vus2i-t, vus2i-q, vs2i-t, vs2i-q (-p<pass>), each 20 words (M200, then C000). A
# reserved word may raise an exception that stops the launch (POWER RISK).
VFPU_RESERVED_WIDTHS_FORMS = ("vus2i-t", "vus2i-q", "vs2i-t", "vs2i-q")
VFPU_RESERVED_WIDTHS_ROWS = tuple((f"{stem}-p{p}", 20)
                                  for p in range(2) for stem in VFPU_RESERVED_WIDTHS_FORMS)
VFPU_RESERVED_WIDTHS_CASES = tuple(case for case, _count in VFPU_RESERVED_WIDTHS_ROWS)
_register_campaign_probe(
    "vfpu-reserved-widths", "PSP-VFPU-RESERVED-001", VFPU_RESERVED_WIDTHS_ROWS,
)


# vfpu-prefix-forms (293, probe_hle_issues.c): the #326 forms that vfpu-prefix-state left out, each without a
# prefix over three operand sets (<form>-n: two words of flags and 3 x 4 words), then over two sets with eight vpfxs
# (-s), eight vpfxt (-t) and eight vpfxd or combined (-d) cells (two words of flags and 8 x 4 words).
VFPU_PREFIX_FORMS = (
    "vsgn-q", "vbfy1-p", "vbfy1-q", "vbfy2-q", "vsrt1-q", "vsrt2-q", "vsrt3-q", "vsrt4-q", "vfad-p", "vfad-t",
    "vfad-q", "vavg-p", "vavg-t", "vavg-q", "vocp-p", "vocp-q", "vsocp-s", "vsocp-p", "vwbn-s", "vrcp-q",
    "vnrcp-q", "vrexp2-q", "vf2h-p", "vf2h-q", "vf2iz-q", "vdet-p", "vsbn-s", "vcrs-t", "vhdp-q", "vscl-q",
    "vdiv-q", "vcmovt-q-1", "vcmovt-q-6", "vqmul-q", "vcrsp-t", "vrot-q", "vtfm4-q", "vhtfm4-q", "vsge-q",
    "vslt-q", "vscmp-q", "vt4444-q", "vt5551-q", "vt5650-q", "vh2f-s", "vh2f-p", "vc2i-s", "vuc2i-s", "vus2i-s",
    "vus2i-p", "vs2i-s", "vs2i-p", "vi2uc-q", "vi2c-q", "vi2us-p", "vi2us-q", "vi2s-p", "vi2s-q", "vi2f-q",
    "vrndi-s", "vrndi-q", "vrndf1-s", "vrndf1-q", "vrndf2-q", "vrnds-s", "vmmov-q", "vmidt-q", "vmscl-q",
    "vmmul-q",
)
# vfpu-prefix-widths (298): the same rows for the other widths, and for two forms written over an operand (-ds, -dt).
VFPU_PREFIX_WIDTHS = (
    "vdiv-t", "vscl-t", "vhdp-p", "vhdp-t", "vdet-t", "vdet-q", "vdot-p", "vdot-t", "vsge-t", "vslt-t",
    "vscmp-t", "vmin-t", "vmax-t", "vsbn-s-word", "vmov-t", "vabs-t", "vneg-t", "vsat0-t", "vsat1-t", "vidt-p",
    "vidt-q", "vzero-q", "vone-q", "vrcp-p", "vrcp-t", "vnrcp-t", "vnsin-q", "vrexp2-t", "vsgn-p", "vsgn-t",
    "vocp-t", "vf2iz-t", "vi2f-t", "vcmovt-t-1", "vcmovt-t-6", "vrndi-p", "vrndi-t", "vrndf1-p", "vrndf1-t",
    "vrndf2-s", "vsbz-s", "vlgb-s", "vcst-t", "vcst-q", "vrot-p", "vrot-t", "vtfm2-p", "vhtfm2-p", "vtfm3-t",
    "vhtfm3-t", "vcrsp-t-ds", "vcrsp-t-dt", "vqmul-q-ds", "vqmul-q-dt", "vmmov-p", "vmmov-t", "vmidt-p",
    "vmidt-t", "vmzero-t", "vmzero-q", "vmone-p", "vmone-q", "vmscl-p", "vmscl-t", "vmmul-p", "vmmul-t",
)
# vfpu-prefix-rest (303): the cells that docs/HARDWARE_ORACLE.md called extended by rule or refused. The last seven write
# a matrix over an operand and have a row <form>-m, that matrix as a whole; `values` are the operands of the two rows
# after it.
VFPU_PREFIX_REST = (
    "vcmp-s", "vcmp-p", "vcmp-t", "vcmp-q", "vsub-p", "vmul-t", "vscl-p", "vmov-p", "vneg-s", "vneg-p", "vabs-s",
    "vabs-p", "vsat1-p", "vmax-s", "vmin-p", "vsge-s", "vsge-p", "vslt-p", "vscmp-s", "vcmovt-s-0", "vcmovt-s-1",
    "vcmovt-p-6", "vcmovt-t-0", "vcmovf-t-1", "vcmovf-t-6", "vtfm2-p", "vhtfm2-p", "vtfm3-t", "vhtfm3-t",
    "vscl-t-r1", "vscl-q-r1", "vscl-q-r2", "vscl-q-r3", "vrcp-q-03", "vrcp-q-30", "vdiv-q-s03", "vdiv-q-s30",
    "vdiv-q-t03", "vqmul-q-s03", "vcrsp-t-t02", "vtfm4-q-dt", "vtfm4-q-ds", "vmscl-q-r2", "vmscl-t-inf", "vmmov-t",
    "vmmul-q-ds", "vmmul-q-dt", "vmscl-q-e", "vmscl-q-k00", "vmscl-q-k33", "vmmov-q-e", "vmmov-t-e",
)
_VFPU_PREFIX_TABLES = (
    ("prefixes-st", 8), ("prefixes-d", 24), ("operands-float", 24), ("operands-compare", 24), ("operands-word", 24))
VFPU_PREFIX_FORMS_ROWS, VFPU_PREFIX_WIDTHS_ROWS = (
    (*_VFPU_PREFIX_TABLES, *((f"{form}-{row}", 14 if row == "n" else 34)
                             for form in forms for row in ("n", "s0", "s1", "t0", "t1", "d0", "d1")))
    for forms in (VFPU_PREFIX_FORMS, VFPU_PREFIX_WIDTHS))
_register_campaign_probe("vfpu-prefix-forms", "PSP-VFPU-PREFIX-002", VFPU_PREFIX_FORMS_ROWS)
_register_campaign_probe("vfpu-prefix-widths", "PSP-VFPU-PREFIX-003", VFPU_PREFIX_WIDTHS_ROWS)
VFPU_PREFIX_REST_ROWS = (
    *_VFPU_PREFIX_TABLES, ("values", 32), ("vsbz-s-values", 32), ("vlgb-s-values", 32),
    *((f"{form}-{row}", 14 if row == "n" else 34) for form in VFPU_PREFIX_REST
      for row in ("n", "s0", "s1", "t0", "t1", "d0", "d1", *(("m",) if form in VFPU_PREFIX_REST[-7:] else ()))))
_register_campaign_probe("vfpu-prefix-rest", "PSP-VFPU-PREFIX-004", VFPU_PREFIX_REST_ROWS)

# Case 309. Branches give taken for each initial CC bit. Each arithmetic cell gives a quad and a checksum.
_register_campaign_probe("vfpu-overlap", "PSP-VFPU-OVERLAP-001", {
    "mtvc-bvt-6": 1,
    **{f"{move}-{branch}-{gap}": 1 for move in ("mtvc", "mtv") for branch in ("bvt", "bvf") for gap in (3, 4, 5)},
    "vrcp-p": 15, "vrcp-t": 25, "vdiv-p": 30, "vdiv-t": 50,
    "vhtfm2": 20, "vhtfm3": 30, "vhtfm4": 35, "vqmul-q": 20,
    **{f"pfx-{form}": 80 for form in ("vsub-s", "vsub-t", "vmul-s", "vmul-p", "vdiv-p")},
    **{f"pfx-{form}": 50 for form in ("vmov-s", "vsat0-s", "vsat0-p", "vsat1-s")},
    **{f"pfx-{form}": 80 for form in ("vmin-s", "vmax-p", "vslt-s", "vscmp-p")},
    **{f"pfx-{form}": 10 for form in ("vscl-s", "vscl-t", "vmscl-p")},
    **{f"pfx-vcmovf-{size}-{cc}": 80 for cc in (1, 6) for size in "sp"},
    **{f"pfx-vcmov{tf}-{size}-{cc}": 80 for size in "spt" for tf in "tf" for cc in range(2, 6)},
})

# ge-sample (109, probe_ge_sample.c): the #282 GE texture sample-point cells. Every draw is
# emitted on every run, so the stream is fixed-shape: per mapping, primitive (triangle pair
# or sprite), filter and texture, one `-draw` record (the GE wait outcome, 7 words) and one
# record per read-back row y 3..18 (16 raw 8888 pixels, x 3..18).
GE_SAMPLE_MAPS = ("1to1", "half", "mag2", "min20", "s16", "s16min")
GE_SAMPLE_PRIMS = ("tri", "spr")
GE_SAMPLE_FILTERS = ("near", "lin")
GE_SAMPLE_TEXTURES = ("u", "v")
GE_SAMPLE_ROWS = tuple(range(3, 19))
GE_SAMPLE_DRAWS = tuple(f"{prim}-{filt}-{m}-{tex}" for m in GE_SAMPLE_MAPS
                        for prim in GE_SAMPLE_PRIMS for filt in GE_SAMPLE_FILTERS
                        for tex in GE_SAMPLE_TEXTURES)
GE_SAMPLE_CASES = tuple(case for draw in GE_SAMPLE_DRAWS
                        for case in (f"{draw}-draw", *(f"{draw}-r{y:02d}" for y in GE_SAMPLE_ROWS)))
_register_campaign_probe(
    "ge-sample", "PSP-GE-SAMPLE-001", {case: (7 if case.endswith("-draw") else 16) for case in GE_SAMPLE_CASES},
)

# dma-timing (118, probe_dmac_timing.c): the #303 DMAC transfer-time and busy-channel cells.
# Every cell is emitted on every run, so the stream is fixed-shape: t-<pair>-<api>-<size>
# for the four main-RAM/VRAM pairs, both APIs and nine sizes (13 words), a-<src offset>-
# <dst offset>-<size> for eleven alignments at two sizes (13 words), then b1 (11), the five
# b2 cells (12), the two b3 cells (17), the six b4 cells (15), then c1-try-<size> and
# c2-memcpy-<size> for thirteen sizes (13), the five b5 cells (16), c3-try-<size> for eleven
# sizes between 0x100 and 0x200 (13), t2-<pair>-m-<size> for six more sizes (13), sixteen
# c4-<size>-<src offset>-<dst offset> byte-level Try cells (16) and six more alignment pairs
# (13).
DMA_TIMING_PAIRS = ("rr", "rv", "vr", "vv")
DMA_TIMING_APIS = ("m", "t")
DMA_TIMING_SIZES = (0x10, 0x40, 0x100, 0x400, 0x1000, 0x4000, 0x10000, 0x40000, 0x100000)
DMA_TIMING_ALIGN = ((0, 0), (1, 0), (0, 1), (1, 1), (2, 2), (4, 4), (8, 8), (16, 16),
                    (4, 0), (0, 4), (32, 0))
DMA_TIMING_ALIGN_SIZES = (0x1000, 0x10000)
DMA_TIMING_B2_CELLS = ("b2-try-null", "b2-try-zero", "b2-memcpy-null", "b2-memcpy-zero",
                       "b2-try-valid")
DMA_TIMING_B3_CELLS = ("b3-second-higher", "b3-second-lower")
DMA_TIMING_B4_CELLS = tuple(f"b4-{pair}-{size:06x}" for pair in ("vv", "rr")
                            for size in (0x10000, 0x40000, 0x100000))
DMA_TIMING_T_CASES = tuple(f"t-{pair}-{api}-{size:06x}" for pair in DMA_TIMING_PAIRS
                           for api in DMA_TIMING_APIS for size in DMA_TIMING_SIZES)
DMA_TIMING_A_CASES = tuple(f"a-{src:02x}-{dst:02x}-{size:06x}" for src, dst in DMA_TIMING_ALIGN
                           for size in DMA_TIMING_ALIGN_SIZES)
DMA_TIMING_C_SIZES = (0x10, 0x20, 0x40, 0x80, 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000,
                      0x4000, 0x8000, 0x10000)
DMA_TIMING_C1_CASES = tuple(f"c1-try-{size:06x}" for size in DMA_TIMING_C_SIZES)
DMA_TIMING_C2_CASES = tuple(f"c2-memcpy-{size:06x}" for size in DMA_TIMING_C_SIZES)
DMA_TIMING_B5_CELLS = ("b5-vv-010000", "b5-vv-040000", "b5-vv-100000", "b5-rr-040000",
                       "b5-rr-0c0000")
DMA_TIMING_C3_SIZES = (0x101, 0x104, 0x108, 0x110, 0x120, 0x140, 0x180, 0x1C0, 0x1F0, 0x1FC,
                       0x1FF)
DMA_TIMING_C3_CASES = tuple(f"c3-try-{size:06x}" for size in DMA_TIMING_C3_SIZES)
DMA_TIMING_T2_SIZES = (0x200, 0x800, 0x2000, 0x8000, 0x20000, 0x80000)
DMA_TIMING_T2_CASES = tuple(f"t2-{pair}-m-{size:06x}" for pair in DMA_TIMING_PAIRS
                            for size in DMA_TIMING_T2_SIZES)
DMA_TIMING_C4 = ((0x109, 0, 0), (0x10C, 0, 0), (0x10F, 0, 0), (0x1F1, 0, 0), (0x1F4, 0, 0),
                 (0x1F8, 0, 0), (0x1FC, 0, 0), (0x1FF, 0, 0), (0x201, 0, 0), (0x20C, 0, 0),
                 (0x10004, 0, 0), (0x200, 1, 0), (0x200, 0, 1), (0x200, 4, 4), (0x1FC, 4, 4),
                 (0x108, 0, 1))
DMA_TIMING_C4_CASES = tuple(f"c4-{size:06x}-{src:02x}-{dst:02x}" for size, src, dst in DMA_TIMING_C4)
DMA_TIMING_ALIGN2 = ((2, 0), (0, 2), (3, 0), (8, 0), (0, 8), (12, 0))
DMA_TIMING_A2_CASES = tuple(f"a-{src:02x}-{dst:02x}-{size:06x}" for src, dst in DMA_TIMING_ALIGN2
                            for size in DMA_TIMING_ALIGN_SIZES)
DMA_TIMING_CASES = (DMA_TIMING_T_CASES + DMA_TIMING_A_CASES + ("b1-try-dest",)
                    + DMA_TIMING_B2_CELLS + DMA_TIMING_B3_CELLS + DMA_TIMING_B4_CELLS
                    + DMA_TIMING_C1_CASES + DMA_TIMING_C2_CASES + DMA_TIMING_B5_CELLS
                    + DMA_TIMING_C3_CASES + DMA_TIMING_T2_CASES + DMA_TIMING_C4_CASES
                    + DMA_TIMING_A2_CASES)
_register_campaign_probe(
    "dma-timing", "PSP-DMAC-002", DMA_TIMING_CASES,
    {
        **{case: 13 for case in DMA_TIMING_T_CASES + DMA_TIMING_A_CASES},
        "b1-try-dest": 11,
        **{case: 12 for case in DMA_TIMING_B2_CELLS},
        **{case: 17 for case in DMA_TIMING_B3_CELLS},
        **{case: 15 for case in DMA_TIMING_B4_CELLS},
        **{case: 13 for case in DMA_TIMING_C1_CASES + DMA_TIMING_C2_CASES + DMA_TIMING_A2_CASES
           + DMA_TIMING_C3_CASES + DMA_TIMING_T2_CASES},
        **{case: 16 for case in DMA_TIMING_B5_CELLS + DMA_TIMING_C4_CASES},
    },
)

# dma-timing-large (211, probe_dmac_timing.c): `tl-setup` (5 words); per bus clock its `clk-<bus>`
# record (3 words) and dma-timing's time cell (13 words) for sceDmacMemcpy at eight sizes up to
# 8 MiB, main RAM to main RAM; `clk-restore`; then 1 MiB at four distances modulo 0x10000.
DMA_TIMING_LARGE_SIZES = (0x1000, 0x10000, 0x40000, 0x100000, 0x200000, 0x300000, 0x400000, 0x800000)
DMA_TIMING_LARGE_APART = (0x40, 0x1000, 0x2000, 0x8000)
DMA_TIMING_LARGE_CASES = (
    "tl-setup",
    *(case for bus in (111, 166)
      for case in (f"clk-{bus}", *(f"tl-{bus}-{size:06x}" for size in DMA_TIMING_LARGE_SIZES))),
    "clk-restore",
    *(f"tp-{offset:04x}" for offset in DMA_TIMING_LARGE_APART))
_register_campaign_probe("dma-timing-large", "PSP-DMAC-003",
                         {case: (5 if case == "tl-setup" else 3 if case.startswith("clk-") else 13)
                          for case in DMA_TIMING_LARGE_CASES})

# insn-trace (119, probe_insn_trace.c): the #312 real-PSP instruction trace. Per fixture of
# tests/fixtures/psp_oracle/insn_trace_fixtures.h, an `<id>-init` record (44 words), one
# `<id>-sNNNN` record per executed instruction (44 words: pc, op, r1..r25, r29..r31, hi,
# lo, selected f0..f3/fcr31, v0..v3/v32, and the store's address and value) and an `<id>-end`
# record (4 words). The step counts are those of the
# fixtures' architectural execution, which Nakagawa's trace of the same words reproduces
# (tools/test_insn_trace.py checks both against this table).
INSN_TRACE_STEPS = (
    ("alu-branch-ls", 105), ("delay-slots", 27), ("fpu-state", 4), ("vfpu-state", 5),
)
INSN_TRACE_CASES = tuple(
    case for fixture, steps in INSN_TRACE_STEPS
    for case in (f"{fixture}-init", *(f"{fixture}-s{step:04d}" for step in range(steps)),
                 f"{fixture}-end"))
_register_campaign_probe(
    "insn-trace", "PSP-TRACE-001", {case: (44 if case.endswith("-init") else 4 if case.endswith("-end") else 44)
     for case in INSN_TRACE_CASES},
)
_register_campaign_probe(
    "insn-trace-exception", "PSP-TRACE-EXCEPTION-001", {"exception-armed": 1}, terminal_case="exception-armed",
)

# hle-intr-order (216, probe_hle_issues.c): #325, two interrupt sources at once. Per cell of the
# k_io_cells table, in order, three passes of 42 words; the VBLANK handler's register and release
# around them.
HLE_INTR_ORDER_CELLS = ("free-alarms", "mask-vbl-alarm", "mask-alarm-vbl", "mask-alarms-ab", "mask-alarms-ba",
                        "mask-alarms-late-first", "mask-vtimer-alarm", "mask-alarm-vtimer", "mask-alarm-again",
                        "hold-vbl-alarm", "hold-alarm-vbl", "hold-alarm-alarm")
_register_campaign_probe(
    "hle-intr-order", "PSP-HLE-INTR-002",
    (("vbl-register", 2), *((f"{cell}-p{i}", 42) for cell in HLE_INTR_ORDER_CELLS for i in range(3)),
     ("vbl-release", 2)),
)

# cpu-edges (209, probe_hle_issues.c): #3915. div/divu edges, sc after a store, a syscall or a
# thread switch, mtic against Status.IE, the Count rate, sceRegCloseRegistry on bad handles.
CPU_EDGES_ROWS = (
    *((f"div-{i:02d}", 6) for i in range(13)),
    *((f"divu-{i:02d}", 6) for i in range(12)),
    *((f"llsc-{name}", 4) for name in (
        "nothing", "store-same", "store-near", "syscall", "thread-switch")),
    ("mtic-enabled", 7), ("mtic-suspended", 7),
    ("count-rate-222", 4), ("count-rate-333", 4), ("count-rate-restore", 4),
    ("registry-close", 2), ("registry-close-forged", 1),
)
_register_campaign_probe("cpu-edges", "PSP-CPU-EDGES-001", CPU_EDGES_ROWS)

# cpu-costs (285), thread-costs (286), scratch-costs (287) and wait-kinds (288), probe_hle_issues.c: #6092's costs, each
# cell at 222 and at 333 MHz. A cost row has the smallest, middle and largest of 15 readings, the units
# in one reading and one more word; in the rows of delays, timeouts, alarms and VTimers the readings are
# microseconds.
CPU_COSTS_CELLS = (
    "empty", "empty-cold", "empty-dirty", "empty-cold-code", "nop", "addu-chain", "mult", "mult-mflo-chain",
    "mult-4nop-mflo", "madd", "div-small-mflo", "divu-large-mflo", "div-32nop-mflo", "div-40nop-mflo", "clz",
    "ext", "seb", "movz", "min", "jump", "call-return", "likely-not-taken", "likely-taken", "load-branch",
    "addu-branch", "load-hit", "load-hit-chase", "load-use", "load-1nop-use", "load-2nop-use", "byte-load-use",
    "store-load-same", "miss-chase", "miss-chase-far", "miss-chase-dirty", "miss-load-lines",
    "miss-store-lines", "code-hit", "code-miss", "uncached-chase", "uncached-chase-far", "uncached-load-words",
    "uncached-store-word", "uncached-store-words", "uncached-8stores-load", "vram-miss-chase",
    "vram-uncached-chase", "vram-uncached-load-words", "vram-uncached-store-word", "vram-uncached-store-words",
    "vram-store-lines", "writeback-all-clean", "writeback-all-dirty", "writeback-invalidate-all-dirty",
    "writeback-64-dirty", "writeback-1k-clean", "writeback-1k-dirty", "writeback-16k-dirty",
    "writeback-invalidate-1k-dirty", "invalidate-1k", "code-invalidate-all", "fpu-add-chain", "fpu-mul-chain",
    "fpu-div-chain", "fpu-div-24nop", "fpu-sqrt-chain", "fpu-sqrt", "fpu-mov", "fpu-to-int-to-float",
    "fpu-compare-branch", "mtc1-mfc1", "fpu-load-1nop-add", "vnop", "vadd-s-chain", "vadd-q-chain",
    "vadd-q-row", "vmul-q-chain", "vmul-q-row", "vdot-q-chain", "vdot-q-row", "vscl-q-chain", "vscl-q-row",
    "vcrsp-t-chain", "vtfm4-q-chain", "vtfm4-q-row", "vmmul-q-chain", "vmmul-q-row", "vdiv-s-chain",
    "vdiv-s-row", "vdiv-q-row", "vsqrt-s-chain", "vsqrt-s-row", "vrcp-s-chain", "vrcp-s-row", "vrcp-q-row",
    "vrsq-s-chain", "vsin-s-chain", "vsin-s-row", "vexp2-s-row", "vlog2-s-row", "vi2f-q-row", "vf2in-q-row",
    "vmov-q-row", "vcmp-vcmovt-q", "lv-q-row", "lv-q-vadd-use", "sv-q-row", "lv-s-row", "mtv-row", "mfv-use",
    "mtv-mfv", "call-suspend-resume", "call-get-thread-id", "call-system-time",
)
SCRATCH_COSTS_CELLS = (
    "empty", "load-hit", "load-hit-chase", "scratch-chase", "scratch-load", "scratch-store",
)
# cpu-loops (248, the same file): each cell in readings of some 1,500 microseconds; the row's last word is the rounds in
# one reading.
CPU_LOOPS_CELLS = (
    "loop", "nop", "addu-row", "addu-chain", "sll-chain", "rotr-chain", "clz-chain", "ext-chain", "ins-chain",
    "seb-chain", "bitrev-chain", "movz-chain", "min-chain", "mult-row", "mult-mflo", "mult-mflo-chain",
    "mult-2nop-mflo", "mult-4nop-mflo", "mult-6nop-mflo", "madd-row", "madd-mflo", "div-mflo",
    "divu-large-mflo", "div-30nop-mflo", "div-36nop-mflo", "div-42nop-mflo", "jump", "call-return",
    "branch-taken", "branch-not-taken", "branch-alternates", "likely-taken", "likely-not-taken", "addu-branch",
    "load-branch", "load-row", "load-chain", "load-use", "load-1nop-use", "load-2nop-use", "byte-load-use",
    "unaligned-load", "store-row", "store-load", "miss-chain", "miss-row", "miss-store-row",
    "miss-load-store-row", "uncached-load-row", "uncached-load-chain", "uncached-load-words",
    "uncached-store-row", "uncached-store-words", "uncached-8stores-load", "edram-miss-row", "edram-miss-chain",
    "edram-uncached-load-row", "edram-uncached-load-chain", "edram-uncached-store-row", "code-near", "code-far",
    "fpu-add-row", "fpu-add-chain", "fpu-mul-row", "fpu-mul-chain", "fpu-div-row", "fpu-div-chain",
    "fpu-div-20nop", "fpu-div-30nop", "fpu-sqrt-row", "fpu-sqrt-chain", "fpu-mov-row", "fpu-to-int-row",
    "fpu-to-int-to-float-chain", "fpu-compare-row", "fpu-compare-branch", "mtc1-row", "mfc1-row", "mfc1-use",
    "fpu-load-row", "fpu-load-1nop-add", "fpu-store-row", "vnop", "vadd-s-row", "vadd-s-chain", "vadd-t-chain",
    "vadd-q-row", "vadd-q-chain", "vadd-q-prefixed-row", "vmul-q-row", "vmul-q-chain", "vdot-q-row",
    "vdot-q-chain", "vhdp-q-chain", "vfad-q-chain", "vscl-q-row", "vscl-q-chain", "vmax-q-row", "vcrsp-t-row",
    "vcrsp-t-chain", "vqmul-q-row", "vqmul-q-chain", "vtfm3-t-row", "vtfm3-t-chain", "vtfm4-q-row",
    "vtfm4-q-chain", "vmmul-t-row", "vmmul-q-row", "vmmul-q-chain", "vdiv-s-row", "vdiv-s-chain",
    "vdiv-s-20nop", "vdiv-q-row", "vsqrt-s-row", "vsqrt-s-chain", "vrcp-s-row", "vrcp-s-chain", "vrcp-q-row",
    "vrsq-s-row", "vrsq-s-chain", "vsin-s-row", "vsin-s-chain", "vasin-s-row", "vexp2-s-row", "vlog2-s-row",
    "vrot-q-row", "vi2f-q-row", "vf2in-q-row", "vmov-q-row", "vmov-q-chain", "vmidt-q-row", "viim-s-row",
    "vcmp-vcmovt-q", "vcmp-branch", "lv-q-row", "lv-q-use", "sv-q-row", "lv-s-row", "sv-s-row", "mtv-row",
    "mfv-row", "mfv-use", "vadd-s-mfv", "call-thread-id", "call-system-time", "call-signal-poll-sema",
    "call-writeback-64", "call-writeback-all",
)
COSTS_DELAYS_US = (1, 2, 5, 10, 20, 50, 100, 150, 200, 210, 250, 300, 400, 500, 700, 1000)
THREAD_COSTS_CELLS = (
    "signal-poll", "empty", "thread-life", "switch-sema", "switch-sema-vfpu", "switch-wakeup",
    *(f"{kind}-{us}" for kind in ("delay", "timeout") for us in COSTS_DELAYS_US),
)

WAIT_KINDS_CELLS = (
    "empty",
    *(f"{kind}-{us}" for kind in (
        "delay", "delay-cb", "delay-clock", "delay-clock-cb", "timeout-sema", "timeout-event", "timeout-mbx",
        "timeout-thread", "alarm", "vtimer") for us in (10, 500)),
    "switch-sema", "switch-sema-no-limit",
)


def _costs_rows(cells: tuple[str, ...], thread: str = "") -> tuple[tuple[str, int], ...]:
    """The rows of one cost case; `thread` names the row that ends each clock's scratchpad thread."""
    return (
        ("clock-found", 3),
        *(row for mhz in (222, 333) for row in (
            (f"clock-{mhz}", 3), *((f"cost-{mhz}-{cell}", 5) for cell in cells),
            *(((f"{thread}-{mhz}", 3),) if thread else ()))),
        ("clock-restored", 3),
    )


CPU_COSTS_ROWS = _costs_rows(CPU_COSTS_CELLS)
THREAD_COSTS_ROWS = _costs_rows(THREAD_COSTS_CELLS)
SCRATCH_COSTS_ROWS = _costs_rows(SCRATCH_COSTS_CELLS, "scratch-thread")
WAIT_KINDS_ROWS = _costs_rows(WAIT_KINDS_CELLS)
_register_campaign_probe("cpu-costs", "PSP-CPU-COSTS-001", CPU_COSTS_ROWS)
_register_campaign_probe("thread-costs", "PSP-THREAD-COSTS-001", THREAD_COSTS_ROWS)
_register_campaign_probe("scratch-costs", "PSP-CPU-COSTS-002", SCRATCH_COSTS_ROWS)
_register_campaign_probe("wait-kinds", "PSP-WAIT-KINDS-001", WAIT_KINDS_ROWS)
_register_campaign_probe("cpu-loops", "PSP-CPU-COSTS-003", _costs_rows(CPU_LOOPS_CELLS))

# io-times (299, probe_hle_issues.c): #6092, in hle_run's order; the rows of times, then the others with their words.
IO_TIMES_READS = (
    "read-512", "read-2048", "read-4096", "read-16384", "read-32768", "read-65536", "read-131072", "read-262144",
    "random-512", "random-4096", "random-32768", "random-65536", "same-512", "same-4096", "odd-place-2048",
    "odd-place-65536", "odd-buffer-2048", "odd-buffer-65536", "flash-512", "flash-4096", "flash-65536",
    "flash-random-4096",
)
IO_TIMES_CALLS = ("call-open", "call-lseek", "call-close", "call-getstat", "call-open-missing", "async-call-65536",
                  "async-done-65536")
_register_campaign_probe(
    "io-times", "PSP-IO-TIMES-001",
    {"card": 8, **dict.fromkeys(("write-open", "write-4096", "write-16384", "write-65536", "write-close"), 8),
     **dict.fromkeys(IO_TIMES_READS + IO_TIMES_CALLS, 8), "share": 4, "wait-state": 9, "two-readers": 7,
     "clock-333": 3, "read-333-4096": 8, "read-333-65536": 8, "clock-restored": 3, "remove": 3},
)

# hle-font-calls (250) and hle-font-faults (251), probe_hle_measure.c: the eight sceLibFont calls of #6094,
# asked of a game's font library. A row has as many words as its kind: an open 9, a code 6, a font's
# or a character's info 9, an image 10. font-hangs counts the groups that never came back.
# hle-font-faults is registered for the record only and is never run again: a cell that is gone from it, a font
# passed as the library, hung a PSP-3000 until a power cycle.
HLE_FONT_CALLS_ROWS = (
    ("font-file", 2),
    # newlib
    ("font-newlib-1", 9), ("font-donelib-1", 6), ("font-newlib-4", 9), ("font-donelib-4", 6),
    ("font-newlib-9", 9), ("font-donelib-9", 6), ("font-newlib-10", 9), ("font-donelib-10", 6),
    ("font-newlib-0", 9), ("font-donelib-0", 6), ("font-newlib-refused", 9),
    # char
    ("font-memory-open", 9), ("font-memory-info", 9), ("font-char-0041", 9), ("font-char-0067", 9),
    ("font-char-0020", 9), ("font-char-005f", 9), ("font-char-0000", 9), ("font-char-0001", 9),
    ("font-char-000a", 9), ("font-char-3042", 9), ("font-char-ffff", 9), ("font-char-10041", 9),
    ("font-char-ffff0041", 9),
    # image
    ("font-image-4", 10), ("font-image-4-reversed", 10), ("font-image-8", 10), ("font-image-24", 10),
    ("font-image-32", 10), ("font-image-again", 10), ("font-image-filled", 10), ("font-image-half-x", 10),
    ("font-image-half-y", 10), ("font-image-narrow", 10), ("font-image-low", 10), ("font-image-one-pixel", 10),
    ("font-image-short-line", 10), ("font-image-width-0", 10), ("font-image-height-0", 10),
    ("font-image-line-0", 10), ("font-image-right-edge", 10), ("font-image-bottom-edge", 10),
    ("font-image-left-of", 10), ("font-image-above", 10), ("font-image-outside-right", 10),
    ("font-image-outside-left", 10), ("font-image-space", 10), ("font-image-005f", 10),
    ("font-image-ffff", 10), ("font-image-3042", 10), ("font-image-10041", 10),
    # open
    ("font-open-index1-mode1", 9), ("font-open-index1-again", 9), ("font-open-index1-mode0", 9),
    ("font-open-index2", 9), ("font-open-index18", 9), ("font-open-index-minus1", 9), ("font-close-index1", 6),
    ("font-close-index1-again", 6), ("font-info-after-closes", 9), ("font-info-index2", 9),
    # limit
    ("font-limit1-open1", 9), ("font-limit1-open2", 9), ("font-limit1-memory", 9),
    ("font-limit1-after-close", 9), ("font-limit2-memory1", 9), ("font-limit2-memory2", 9),
    ("font-limit2-memory3", 9), ("font-limit9-same1", 10),
    # closed
    ("font-closed-close", 6), ("font-closed-info", 9), ("font-closed-close-again", 6),
    ("font-hangs", 2),
)
HLE_FONT_FAULTS_ROWS = (
    ("font-file", 2),
    ("font-newlib-no-free", 9), ("font-image-format-5", 10), ("font-image-format-ff", 10),
    ("font-memory-size-0", 9), ("font-memory-size-16", 9), ("font-memory-half", 9), ("font-memory-null", 9),
    ("font-memory-zeros", 9), ("font-char-null-out", 6), ("font-info-null-out", 6), ("font-image-null", 6),
    ("font-image-no-buffer", 10), ("font-cleared-info", 9), ("font-cleared-char", 9),
    ("font-cleared-image", 10), ("font-cleared-close", 6), ("font-zeros-info", 9), ("font-zeros-char", 9),
    ("font-zeros-close", 6), ("font-lib-as-font-info", 9), ("font-lib-as-font-char", 9),
    ("font-lib-as-font-image", 10), ("font-lib-as-font-close", 6), ("font-font-as-lib-open", 9),
    ("font-hangs", 2),
)
_register_campaign_probe("hle-font-calls", "PSP-HLE-FONT-CALLS-001", HLE_FONT_CALLS_ROWS)
_register_campaign_probe("hle-font-faults", "PSP-HLE-FONT-CALLS-002", HLE_FONT_FAULTS_ROWS)
# intr-cause (120, probe_hle_issues.c): the #325 COP0 interrupt state. Every row is emitted
# on every run, so the stream is fixed-shape: four snapshots with interrupts enabled, then per
# pass 25 snapshots 1 ms apart inside a sceKernelCpuSuspendIntr window, one snapshot 200 us
# after the resume and the window summary. A snapshot row is Cause plus six words (Status,
# Count, interrupt-enable word, time offset, vcount, kuKernelCall return); the summary has four.
INTR_CAUSE_ENABLED = 4
INTR_CAUSE_SNAPS = 25
INTR_CAUSE_PASSES = 2
INTR_CAUSE_CASES = tuple(f"cause-enabled-{i}" for i in range(INTR_CAUSE_ENABLED)) + tuple(
    case for p in range(INTR_CAUSE_PASSES)
    for case in (*(f"cause-masked-p{p}-t{k:02d}" for k in range(INTR_CAUSE_SNAPS)),
                 f"cause-resumed-p{p}", f"cause-window-p{p}"))
_register_campaign_probe(
    "intr-cause", "PSP-INTR-CAUSE-001", {case: (4 if case.startswith("cause-window-") else 6) for case in INTR_CAUSE_CASES},
)

# #1375 PSP-NULLCODE-001. One launch first records exact entry snapshots ($ra, $sp,
# $gp, $a0-$a3, $t0-$t3), then records all four NULL registration results. These are
# observations, so the parser validates only their shape.
_register_campaign_probe(
    "null-code-registration", "PSP-NULLCODE-001",
    ("thread-entry", "thread-entry-setup", "callback-entry", "callback-entry-setup",
     "alarm-entry", "alarm-entry-setup", "vtimer-entry", "vtimer-entry-setup",
     "vblank-subintr-entry", "vblank-subintr-setup", "create-thread-null",
     "create-callback-null", "register-subintr-null", "register-subintr-null-not-invoked",
     "ge-drawsync-idle", "ge-set-callback-null", "ge-set-callback-null-not-invoked"),
    {case: 11 for case in (
        "thread-entry", "callback-entry", "alarm-entry", "vtimer-entry", "vblank-subintr-entry",
    )} | {
        "thread-entry-setup": 6, "callback-entry-setup": 4,
        "alarm-entry-setup": 2, "vtimer-entry-setup": 5, "vblank-subintr-setup": 6,
        "create-thread-null": 3, "create-callback-null": 3,
        "register-subintr-null": 3, "register-subintr-null-not-invoked": 1,
        "ge-drawsync-idle": 6, "ge-set-callback-null": 2,
        "ge-set-callback-null-not-invoked": 1,
    },
)
_register_campaign_probe(
    "null-thread-invocation", "PSP-NULLCODE-001",
    {"null-thread-armed": 2, "null-thread-started": 7},
)
_register_campaign_probe(
    "null-callback-invocation", "PSP-NULLCODE-001",
    {"null-callback-armed": 2, "null-callback-checked": 7},
)

# The fetch itself ends the PRX. The one SKIP record names the target armed for the
# fault; the runner's retained `exprint` reply is the source of exception fields.
for _fetch_case in (
    "exception-a3-fetch-zero", "exception-a3-fetch-08000000", "exception-a3-fetch-40000000",
):
    _register_campaign_probe(
        _fetch_case, "PSP-EXCEPTION-FETCH-001", (), {"fetch-armed": 1},
        terminal_case="fetch-armed",
    )

# ge-through-z (185, probe_ge_sample.c): through-mode vertex z outside 0..65535, fractional,
# infinite and NaN. Per cell, in order, one `-draw` record (16 words: the GE wait outcome, the
# list length, the z bits, the colour pixels written, the colour at the sprite centre and the
# changed depth words) and one `-z` record (the depth words of the sprite's centre row). Last,
# `vram-restore`: the 32-bit words of VRAM 0x110000..0x120fff the case wrote back and how many
# then differed from its saved copy.
GE_THROUGH_Z_CELLS = (
    "zm1", "zm0p5", "z0", "z0p5", "z1p5", "z65535", "z65535p5", "z65536", "z70000", "zinf",
    "znan",
)
GE_THROUGH_Z_ROWS = (
    *(row for cell in GE_THROUGH_Z_CELLS for row in ((f"{cell}-draw", 16), (f"{cell}-z", 16))),
    ("vram-restore", 2),
)
GE_THROUGH_Z_CASES = tuple(case for case, _count in GE_THROUGH_Z_ROWS)
_register_campaign_probe(
    "ge-through-z", "PSP-GE-THROUGHZ-001", GE_THROUGH_Z_ROWS,
)

# ge-raster (123, probe_ge_sample.c): the #343 GE raster corpus. The cells are the gr_cells
# table of the block probe_ge_sample.c shares with tests/native/hle_thread_selftest.c, in order. Per
# cell, one `-draw` record (9 words: the GE wait outcome, the list length and the window's
# FNV-1a 64 digest, low word first) and one record per window row y 0..3 (16 pixels, x 16..31).
GE_RASTER_CELLS = (
    "b-sa-isa", "b-fix", "b-fix-ff", "b-dc-sc", "b-idc-isc", "b-da-ida", "b-2sa-2isa",
    "b-2isa-2sa", "b-2da-2ida", "b-sub-sa-fix", "b-rsub-sa-isa", "b-min", "b-max", "b-abs",
    "b-eq6", "b-eq7", "b-fac11-15", "b565-sa-isa", "b5551-sa-isa", "b4444-sa-isa",
    "b565-da-ida", "b-2sa-fix0", "b-2isa-fix0", "b-2da-fix0", "b-ffix-2isa", "b-ffix-2ida",
    "b5551-da-ida", "b4444-da-ida", "at-f0", "at-f1", "at-f2", "at-f3", "at-f4", "at-f5",
    "at-f6", "at-f7", "at-mask", "at-gt0", "ct-never", "ct-always", "ct-eq", "ct-ne",
    "ct-eq-mix", "st-f0", "st-f1", "st-f2", "st-f3", "st-f4", "st-f5", "st-f6", "st-f7",
    "st-op0", "st-op1", "st-op2", "st-op3", "st-op4", "st-op5", "st-op6", "st-op7", "st-mask",
    "st4444-incr", "st4444-decr", "st4444-repl", "st4444-lt", "st5551-incr", "st5551-decr",
    "st5551-repl7f", "st5551-inv", "st565-repl", "st565-eq0", "z-f0", "z-f1", "z-f2", "z-f3",
    "z-f4", "z-f5", "z-f6", "z-f7", "z-lt-st", "z-gt-st", "tf-mod-rgb", "tf-mod-rgb-x2",
    "tf-mod-rgba", "tf-mod-rgba-x2", "tf-dec-rgb", "tf-dec-rgb-x2", "tf-dec-rgba",
    "tf-dec-rgba-x2", "tf-bld-rgb", "tf-bld-rgb-x2", "tf-bld-rgba", "tf-bld-rgba-x2",
    "tf-rep-rgb", "tf-rep-rgb-x2", "tf-rep-rgba", "tf-rep-rgba-x2", "tf-add-rgb",
    "tf-add-rgb-x2", "tf-add-rgba", "tf-add-rgba-x2", "tf-mod-rgba-w", "tf-mod-rgba-1",
    "tfa-mod-rgba", "tfa-dec-rgba", "tfa-bld-rgba", "tfa-rep-rgba", "tfa-add-rgba",
    "tfa-mod-rgb", "tx-5650", "tx-5551", "tx-4444", "tx-c8-8888", "tx-c8-sh4", "tx-c8-5551",
    "tx-c4-4444", "tx-c4-off3", "tx-c4-bw48", "tx-c4-bw64", "tx-8888-bw20", "tx-c8-bw24",
    "wr-c-neg", "wr-w-neg", "wr-uw-vc", "wr-c-big", "wr-w-big", "wr-w-min4", "wr-w-neg-lin",
    "wr-c-neg-lin", "e-tri0", "e-tri1", "e-tri2", "e-tri3", "e-tri4", "e-tri5", "e-tri6",
    "e-tri7", "e-line0", "e-line1", "e-line2", "e-line3", "e-points", "fmt-565", "fmt-5551",
    "fmt-4444", "dth-565", "dth-5551", "dth-4444", "dth-8888", "dth-565-b", "msk-8888",
    "msk-565", "msk-4444", "msk-8888-st", "lo-0", "lo-1", "lo-2", "lo-3", "lo-4", "lo-5",
    "lo-6", "lo-7", "lo-8", "lo-9", "lo-10", "lo-11", "lo-12", "lo-13", "lo-14", "lo-15",
    "lo-565-xor", "clr-c", "clr-a", "clr-ca", "clr-ca-msk", "clr-ca-dth565", "clr-ca-dth8888",
    "clr-c-565", "clr-ca-blend", "clr-ca-atest", "clr-a-4444", "xf-tri", "xf-plain", "fog-a",
    "fog-b", "fog-c", "fog-k0-b", "fog-k0-c", "fog-k1-b", "fog-k1-c",
)
GE_RASTER_ROWS = tuple(range(4))
GE_RASTER_CASES = tuple(case for cell in GE_RASTER_CELLS
                        for case in (f"{cell}-draw", *(f"{cell}-r{y}" for y in GE_RASTER_ROWS)))
_register_campaign_probe(
    "ge-raster", "PSP-GE-RASTER-001", {case: (9 if case.endswith("-draw") else 16) for case in GE_RASTER_CASES},
)

# ge-raster-bounds (187, probe_ge_sample.c): #2193's raster bounds cells. First `display-check`
# (9 words: the display buffer, word 6 refuse | overlap << 1 where refuse means a framebuffer is
# scanned out or the display could not be read (#3343) and overlap, a diagnostic, means the
# displayed span overlaps the probe's VRAM block, then whether the GE idled);
# when it is SKIP every later record is SKIP with the same word count. Then per cell of the
# grb_cells table, in order: one `-draw` record (9 words: the probe's own list's wait outcome,
# the list length, fbw and zbw), then the cell's reads of the grb_reads table in order, each a summary (8 words:
# the pixel count; the drawn, cleared, fill and other counts; the first other value and its
# index; the first pixel) or 16 raw pixels. After the last cell, `vram-restore` (2 words).
GE_RASTER_BOUNDS_READS: tuple[tuple[str, tuple[tuple[str, int], ...]], ...] = (
    ("raster-512-x511", (("all", 8), ("c480", 8), ("row16", 8), ("r0-x496", 16))),
    ("raster-500-x511", (("all", 8), ("r15-x488", 8), ("row16-x0", 8), ("row16-x12", 8),
                         ("r16-x0", 16))),
    ("raster-256-x479", (("all", 8), ("rows100to109", 8), ("row110-x0", 8),
                         ("row110-x224", 8), ("row99", 8), ("row111", 8), ("r110-x216", 16))),
    ("depth-zbw256-past", (("z-all", 8), ("z-row0", 8), ("z-rows1to10", 8),
                           ("z-rows11to271", 8), ("z-row272", 8), ("c-all", 8),
                           ("c-sprite", 8), ("z-r1-x0", 16), ("z-r10-x240", 16))),
    ("depth-clear-scissor", (("z-all", 8), ("z-in", 8), ("z-out", 8), ("c-all", 8),
                             ("z-r0-x92", 16), ("z-r271-x92", 16))),
)
GE_RASTER_BOUNDS_CELLS = tuple(cell for cell, _reads in GE_RASTER_BOUNDS_READS)
GE_RASTER_BOUNDS_ROWS = (
    ("display-check", 9),
    *(row for cell, reads in GE_RASTER_BOUNDS_READS
      for row in ((f"{cell}-draw", 9), *((f"{cell}-{read}", count) for read, count in reads))),
    ("vram-restore", 2),
)
_register_campaign_probe(
    "ge-raster-bounds", "PSP-GE-RASTER-002", GE_RASTER_BOUNDS_ROWS,
)

# ge-depth-round (188, probe_ge_sample.c): #343's depth rounding cells in the ge-raster window
# and record shape. Per cell of the gdr_cells table, in order: one `-draw` record (9 words, as
# ge-raster's), one record per window row y 0..3 (16 pixels) and one `-pass` record (4 words:
# the pass mask of pixels 0..31 and 32..63, the kept and the other counts).
GE_DEPTH_ROUND_CELLS = ("zr-thru-eq", "zr-thru-gt", "zr-xf-eq")
GE_DEPTH_ROUND_CASES = tuple(
    case for cell in GE_DEPTH_ROUND_CELLS
    for case in (f"{cell}-draw", *(f"{cell}-r{y}" for y in GE_RASTER_ROWS), f"{cell}-pass"))
_register_campaign_probe(
    "ge-depth-round", "PSP-GE-RASTER-003", {case: 9 if case.endswith("-draw") else 4 if case.endswith("-pass") else 16
     for case in GE_DEPTH_ROUND_CASES},
)

# ge-depth-bounds (192, probe_ge_sample.c): #2193's depth bounds cells, read as colour through
# depth tests. First `display-check` (9 words, as ge-raster-bounds') and `edram` (2 words: the
# eDRAM size and address); when either is SKIP every later record is SKIP with the same word
# count. Then per cell of the gdb_cells table, in order: one `-draw` record (9 words), then for a
# tag cell, per half (`in`, `past`), the `-blue`, `-yellow`, `-red` and `-rest` group masks of
# rows 0..15 (16 words each) and a `-sum` (9 words: the pixel count, the blue, yellow, red, white,
# green, fill and other counts, the first other pixel); for dc-scissor the `in` and `out` sums and
# two raw rows (16 pixels each). Every cell ends with `-zp` and `-zv` (8 words each: position-free
# counts of the depth block through the plain and the 0x04200000 mirror), and ctl-zbw512 adds
# `-zx` (3 words). After the last cell, `vram-restore` (2 words).
GE_DEPTH_BOUNDS_TAG_CELLS = ("ctl-zbw512", "dw-test-zbw256", "dw-clear-zbw256", "dr-zbw256")
GE_DEPTH_BOUNDS_CELLS = (*GE_DEPTH_BOUNDS_TAG_CELLS, "dc-scissor")
GE_DEPTH_BOUNDS_HALF_READS = (("blue", 16), ("yellow", 16), ("red", 16), ("rest", 16), ("sum", 9))


def _ge_depth_bounds_rows() -> tuple[tuple[str, int], ...]:
    rows: list[tuple[str, int]] = [("display-check", 9), ("edram", 2)]
    for cell in GE_DEPTH_BOUNDS_CELLS:
        rows.append((f"{cell}-draw", 9))
        if cell in GE_DEPTH_BOUNDS_TAG_CELLS:
            rows.extend((f"{cell}-{half}-{read}", count)
                        for half in ("in", "past") for read, count in GE_DEPTH_BOUNDS_HALF_READS)
        else:
            rows.extend(((f"{cell}-in-sum", 9), (f"{cell}-out-sum", 9),
                         (f"{cell}-r0-x92", 16), (f"{cell}-r271-x92", 16)))
        rows.extend(((f"{cell}-zp", 8), (f"{cell}-zv", 8)))
        if cell == "ctl-zbw512":
            rows.append((f"{cell}-zx", 3))
    rows.append(("vram-restore", 2))
    return tuple(rows)


GE_DEPTH_BOUNDS_ROWS = _ge_depth_bounds_rows()
_register_campaign_probe(
    "ge-depth-bounds", "PSP-GE-RASTER-004", GE_DEPTH_BOUNDS_ROWS,
)

# ge-time-* (275 to 279, probe_ge_sample.c, PSP-GE-TIME-001 to -005): the GE time of the classes ge-timing did
# not cover. `setup` (5 words), one 15-word record per cell in order, and `clocks-back`. Shape and order
# only: the stream measures time, so no word is asserted.
GE_TIME_CELLS: dict[str, str] = {
    "ge-time-vertex": """
        c-pos32 c-pos16 c-pos8 c-strip fan i16 i16-255 i16-same i8-255 i8-same i32 i16-pos16 i16-pos8 i8-pos16
        i8-pos8 i16-strip c-col8888 col565 col5551 col4444 c-uv32 uv16 uv8 c-nrm32 nrm16 nrm8 p16-c565 p16-uv16
        p16-n8 p8-uv8 p16-uv16-c565 p16-uv16-n8 p16-uv8-n8 pf-uvf-c8888 pf-uvf-nf p16-all16-i16 c-w32-1 w16-1 w8-1
        w32-2 w32-3 c-w32-4 w16-4 w8-4 w16-8 w8-8 w8-4-p16-n8 w8-8-p16-n8-uv16 c-lights0 c-lights1 lights2 lights3
        c-lights4 dir-spec1 dir-spec4 dir-pow4 point1 point4 spot1 spot4 spot-spec4 lights4-p16-n8 morph2 morph4
        morph8 morph2-p16 morph2-nf bez-4x4-1 bez-4x4-2 bez-4x4-4 bez-4x4-8 bez-4x4-16 bez-7x7-4 bez-4x4-4-p16
        bez-4x4-4-uvc spl-4x4-4 spl-4x4-8 spl-7x7-4
    """,
    "ge-time-through": """
        c-tri-p16-c8888 tri-p16 tri-pf tri-p16-c565 tri-p16-c4444 tri-p16-uv16 tri-pf-uvf tri-p16-uv16-c8888
        tri-pf-uvf-c8888 strip thru-fan sprite sprite-uv16 sprite-pf-uvf point point-pf spr-2x16 tris-2x16 spr-4x16
        tris-4x16 spr-8x16 tris-8x16 spr-16x16 tris-16x16 spr-32x16 tris-32x16 spr-40x16 tris-40x16 spr-48x16
        tris-48x16 spr-60x16 tris-60x16 spr-80x16 tris-80x16 spr-160x16 tris-160x16 spr-480x16 tris-480x16 spr-8x128
        tris-8x128 spr-32x128 tris-32x128 spr-480x128 tris-480x128 spr-480x4 tris-480x4 spr-32x2 tris-32x2 line-1x0
        line-8x0 line-32x0 line-128x0 line-400x0 line-0x8 line-0x32 line-0x128 line-8x8 line-32x32 line-128x128
        line-128x32 line-32x128 lines-8x0 lines-32x32 lines-128x0
    """,
    "ge-time-texture": """
        c-565-64 c-565-512 c-8888-64 c-8888-512 c-t8-512 c-8888s-512 5551-64 5551-512 5551s-512 4444-64 4444-512
        4444s-512 t16-64 t16-512 t32-64 t32-512 t4-128 t4-256 t4s-128 t4s-256 t8s-64 t8s-128 t8s-256 565s-128
        565s-256 8888s-32 8888-8 8888-16 8888-32 565-16 565-32 t8-32 8888-64x32 8888-32x64 8888-512x64 8888-64x512
        8888-256x128 8888-128x256 565-512x64 565-64x512 565-128x64 t8-512x64 t8-64x512 t8-128x64 t8s-512x256
        t4-512x256 8888-512-mag 8888-512-min 8888-512-lin t8s-256-lin 4444s-256-lin 565-64-lin 8888s-64-lin
        8888-512-half 8888-512-halflin 8888-512-x2 8888-512-x4 t8s-512-half t8s-512-x2 t8s-512-x4 8888s-512-half
        8888s-512-x2 8888s-512-x2lin v-8888-64 v-8888-512 v-8888s-512 v-565-512 v-565s-512 v-t8-512 v-t8s-512
        v-t4s-512 v-8888-512-lin c-dxt1-512 dxt3-64 dxt3-512 dxt5-64 dxt5-512 dxt5-512-lin
    """,
    "ge-time-fill": """
        w4-565 w8-565 w16-565 w24-565 w32-565 w33-565 w34-565 w36-565 w40-565 w47-565 w48-565 w56-565 w60-565
        w63-565 w64-565 w96-565 w4-5551 w32-5551 w40-5551 w60-5551 w4-4444 w32-4444 w40-4444 w60-4444 w4-8888
        w8-8888 w16-8888 w24-8888 w32-8888 w33-8888 w34-8888 w36-8888 w40-8888 w47-8888 w48-8888 w56-8888 w60-8888
        w63-8888 w64-8888 w96-8888 base-8888 base-565 blend-8888 blend-565 blend-add-8888 blend-add-565
        blend-min-8888 blend-min-565 atest-8888 atest-565 atest-fail-8888 atest-fail-565 dither-8888 dither-565
        fog-8888 fog-565 sten-keep-8888 sten-keep-565 sten-repl-8888 sten-repl-565 sten-incr-8888 sten-incr-565
        sten-fail-8888 sten-fail-565 ctest-8888 ctest-565 ctest-fail-8888 ctest-fail-565 logic-xor-8888
        logic-xor-565 logic-copy-8888 logic-copy-565 mask-rgb-8888 mask-rgb-565 mask-all-8888 mask-all-565
        mask-a-8888 mask-a-565 z-test-8888 z-test-565 z-write-8888 z-write-565 z-fail-8888 z-fail-565 blend-z-8888
        blend-z-565 blend-dith-8888 blend-dith-565 aa-8888 aa-565 clr-c-8888 clr-c-565 clr-a-8888 clr-a-565
        clr-ca-8888 clr-ca-565 clr-z-8888 clr-z-565 clr-cz-8888 clr-cz-565 clr-caz-8888 clr-caz-565 z-w4-8888
        z-w4-565 z-w8-8888 z-w8-565 z-w16-8888 z-w16-565 z-w32-8888 z-w32-565 z-w48-8888 z-w48-565 z-w64-8888
        z-w64-565 clr-w4-8888 clr-w4-565 clr-w8-8888 clr-w8-565 clr-w16-8888 clr-w16-565 clr-w32-8888 clr-w32-565
        clr-w48-8888 clr-w48-565 clr-w64-8888 clr-w64-565
    """,
    "ge-time-misc": """
        clut32-1 clut32-2 clut32-4 clut32-8 clut32-16 clut32-32 clut16-1 clut16-2 clut16-4 clut16-8 clut16-16
        clut16-32 sw-none-8888 sw-none-t8 sw-flush-8888 sw-flush-t8 sw-tex-8888 sw-tex-t8 sw-tex-clut-8888
        sw-tex-clut-t8 sw-sync-8888 sw-sync-t8 sw-blend-8888 sw-blend-t8 tri-1 tri-2 tri-4 tri-8 tri-16 tri-32
        tri-64 tri-128 tri-tex-1 tri-tex-2 tri-tex-4 tri-tex-8 tri-tex-16 tri-tex-32 tri-tex-64 tri-tex-128
        tri-tex-bz-1 tri-tex-bz-2 tri-tex-bz-4 tri-tex-bz-8 tri-tex-bz-16 tri-tex-bz-32 tri-tex-bz-64 tri-tex-bz-128
        xvv-16-4x128 xvv-32-4x128 xvv-16-16x128 xvv-32-16x128 xvv-16-64x128 xvv-32-64x128 xvv-16-256x128
        xvv-32-256x128 xvv-16-512x128 xvv-32-512x128 xvv-16-512x16 xvv-32-512x16 xrv-16-4x128 xrv-32-4x128
        xrv-16-16x128 xrv-32-16x128 xrv-16-64x128 xrv-32-64x128 xrv-16-256x128 xrv-32-256x128 xrv-16-512x128
        xrv-32-512x128 xrv-16-512x16 xrv-32-512x16 xvr-16-4x128 xvr-32-4x128 xvr-16-16x128 xvr-32-16x128
        xvr-16-64x128 xvr-32-64x128 xvr-16-256x128 xvr-32-256x128 xvr-16-512x128 xvr-32-512x128 xvr-16-512x16
        xvr-32-512x16 xrr-16-4x128 xrr-32-4x128 xrr-16-16x128 xrr-32-16x128 xrr-16-64x128 xrr-32-64x128
        xrr-16-256x128 xrr-32-256x128 xrr-16-512x128 xrr-32-512x128 xrr-16-512x16 xrr-32-512x16
    """,
}
# ge-time-all (1275) runs the five in one launch, the block transfers last.
GE_TIME_CELLS["ge-time-all"] = " ".join(
    GE_TIME_CELLS[f"ge-time-{_part}"] for _part in ("fill", "through", "texture", "vertex", "misc"))
for _number, (_case, _cells) in enumerate(GE_TIME_CELLS.items(), 1):
    _register_campaign_probe(
        _case, f"PSP-GE-TIME-00{_number}",
        {"setup": 5, **{cell: 15 for cell in _cells.split()}, "clocks-back": 0},
    )

# ge-aa-line (194, probe_ge_aa_line.c): #3325's antialiased-line cells. First `display-check`
# (9 words, as ge-depth-bounds') and `edram` (2 words); when either is SKIP every later record
# is SKIP with the same word count. Then per draw of GE_AA_LINE_DRAWS (family, then geometry,
# in the C tables' order) `<draw>-draw` (46 words: the bounded wait outcome, the last word the
# list wrote for each command of GE_AA_LINE_STATE_CMDS, vertex 0's and 1's u, v, x, y float bits,
# the vertex colour and the window origin) and `<draw>-w0`..`-w7` (32 words: rows 2k and 2k + 1
# of the 16x16 window x 34..49, y 4..19, raw). After the last draw `vram-restore` (2 words). The
# decoders below read those records; they assert the stream's shape, never a PSP result.
GE_AA_LINE_CASE = "ge-aa-line"
GE_AA_LINE_TEST = "PSP-GE-AALINE-001"
GE_AA_LINE_DRAW_WORDS = 46
GE_AA_LINE_WINDOW_WORDS = 32
GE_AA_LINE_WINDOW_RECORDS = 8
GE_AA_LINE_WINDOW = (34, 4, 16)   # x0, y0, side
GE_AA_LINE_STATE_CMDS = (0x12, 0x04, 0x25, 0xD2, 0x1E, 0xC3, 0xC6, 0xC9, 0x21, 0xDF, 0xE0, 0xE1,
                         0x22, 0xDB, 0x20, 0xE2, 0xE3, 0xE4, 0xE5, 0x24, 0xDC, 0xDD, 0xA0, 0xA8,
                         0xB8, 0x50, 0x4C, 0x4D)
GE_AA_LINE_MARK8888 = 0xC3
# Drawing-coordinate vertices of each geometry (gal_geoms).
GE_AA_LINE_GEOMS: tuple[tuple[str, tuple[tuple[float, float], ...]], ...] = (
    ("h", ((36.25, 12.3125), (47.75, 12.3125))),
    ("v", ((40.6875, 6.25), (40.6875, 17.75))),
    ("sh", ((36.125, 9.5625), (47.6875, 13.375))),
    ("st", ((38.375, 6.1875), (42.0625, 17.8125))),
    ("d45", ((36.3125, 6.3125), (47.3125, 17.3125))),
    ("rev", ((47.6875, 13.375), (36.125, 9.5625))),
    ("strip", ((36.5, 16.25), (40.25, 7.5), (44.75, 15.875), (47.5, 6.75), (38.0625, 11.4375))),
    ("py14", ((40.3125, 6.25), (41.3125, 15.875))),
    ("py13", ((38.3125, 6.25), (39.3125, 16.8125))),
    ("py15", ((42.3125, 5.25), (43.3125, 17.9375))),
    ("px14", ((36.25, 10.3125), (46.875, 11.3125))),
    ("ny2", ((44.3125, 17.75), (45.3125, 7.125))),
    ("nx2", ((47.75, 14.3125), (38.125, 15.3125))),
    ("pyb", ((37.3125, 6.75), (38.3125, 13.25))),
    ("strip-r", ((38.0625, 11.4375), (47.5, 6.75), (44.75, 15.875), (40.25, 7.5), (36.5, 16.25))),
    ("strip2", ((36.25, 6.25), (39.3125, 15.875), (47.875, 17.3125), (44.3125, 7.125))),
    ("s1", ((40.3125, 10.3125), (40.5625, 10.4375))),
    ("s2", ((40.3125, 10.3125), (40.8125, 10.5))),
    ("s3", ((40.3125, 10.3125), (41.0625, 10.625))),
    ("s4", ((40.3125, 10.3125), (41.3125, 10.5625))),
    ("s5", ((40.6875, 10.3125), (42.1875, 10.75))),
    ("s6", ((40.4375, 10.4375), (42.4375, 11.1875))),
    ("s7", ((40.125, 10.125), (42.625, 11.375))),
    ("s8", ((40.3125, 10.3125), (40.6875, 11.5625))),
    ("s9", ((40.6875, 11.5625), (40.3125, 10.3125))),
    ("sk1", ((36.25, 12.25), (37.75, 12.875), (39.0625, 11.6875), (40.5, 12.5), (41.25, 13.875))),
    ("sk2", ((44.25, 8.25), (44.8125, 8.5), (45.25, 8.9375), (45.5, 9.625), (45.9375, 10.0))),
    ("s0", ((40.3125, 10.3125), (40.3125, 10.3125))),
)
_GAL_SHORT = tuple(name for name, _p in GE_AA_LINE_GEOMS[16:])
_GAL_RULE = ("py14", "py13", "py15", "px14", "ny2", "nx2", "pyb", "strip-r", "strip2")
_GAL_LINES = ("h", "v", "sh", "st", "d45", "rev")
# Texture name: (width, height, the UV mapping's v base). u = x + 128.25 and v = base - y.
GE_AA_LINE_TEXTURES = {"u512": (512, 64, 64.25), "v512": (512, 64, 64.25),
                       "u256": (256, 32, 32.25), "white": (8, 8, 0.0), "self": (512, 512, 64.25)}


@dataclass(frozen=True)
class GeAaLineFamily:
    """One row of gal_families in probe_ge_aa_line.c."""

    name: str
    xf: bool          # transform mode (else through mode)
    fb: str           # "8888" or "5551"
    tex: str          # "none" or a GE_AA_LINE_TEXTURES name
    lin: bool         # bilinear filtering
    tfunc: str        # "rgb" (REPLACE, RGB), "rgba" (REPLACE, RGBA), "mod" (MODULATE, RGBA)
    blend: str        # "off", "rd" (SRC_ALPHA, FIX 0), "sa" (SRC_ALPHA, 1 - SRC_ALPHA), "fix"
    aa: bool
    va: int           # vertex alpha (the vertex colour is white)
    atest: bool       # alpha test GREATER 0
    dither: bool
    mark: bool        # the stencil marker
    geoms: tuple[str, ...]


def _gal(name: str, xf: int, fb: str, tex: str, lin: int, tfunc: str, blend: str, aa: int, va: int,
         atest: int, dither: int, mark: int, geoms: tuple[str, ...] = _GAL_LINES) -> GeAaLineFamily:
    return GeAaLineFamily(name, bool(xf), fb, tex, bool(lin), tfunc, blend, bool(aa), va,
                          bool(atest), bool(dither), bool(mark), geoms)


GE_AA_LINE_FAMILIES = (
    _gal("c-rd", 0, "8888", "none", 0, "rgb", "rd", 1, 255, 0, 0, 1, (*_GAL_LINES, "strip", *_GAL_RULE, *_GAL_SHORT)),
    _gal("c-rd-a64", 0, "8888", "none", 0, "rgb", "rd", 1, 64, 0, 0, 1),
    _gal("c-rd-a0", 0, "8888", "none", 0, "rgb", "rd", 1, 0, 0, 0, 1),
    _gal("c-off", 0, "8888", "none", 0, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("c-sa", 0, "8888", "none", 0, "rgb", "sa", 1, 255, 0, 0, 1, (*_GAL_LINES, "strip", *_GAL_RULE, *_GAL_SHORT)),
    _gal("c-fix", 0, "8888", "none", 0, "rgb", "fix", 1, 255, 0, 0, 1),
    _gal("n-rd", 0, "8888", "none", 0, "rgb", "rd", 0, 255, 0, 0, 1, (*_GAL_LINES, "strip")),
    _gal("n-sa", 0, "8888", "none", 0, "rgb", "sa", 0, 255, 0, 0, 1),
    _gal("c-rd-gt", 0, "8888", "none", 0, "rgb", "rd", 1, 255, 1, 0, 1),
    _gal("xc-rd", 1, "8888", "none", 0, "rgb", "rd", 1, 255, 0, 0, 1),
    _gal("c-sa-5551", 0, "5551", "none", 0, "rgb", "sa", 1, 255, 0, 0, 1),
    _gal("t-u512-n", 0, "8888", "u512", 0, "rgb", "off", 1, 255, 0, 0, 1, (*_GAL_LINES, "strip")),
    _gal("t-u512-l", 0, "8888", "u512", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("t-v512-n", 0, "8888", "v512", 0, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("t-v512-l", 0, "8888", "v512", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("tn-u512-n", 0, "8888", "u512", 0, "rgb", "off", 0, 255, 0, 0, 1),
    _gal("t-u256-n", 0, "8888", "u256", 0, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("t-u256-l", 0, "8888", "u256", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("xt-u512-n", 1, "8888", "u512", 0, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("xt-u512-l", 1, "8888", "u512", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("xt-v512-l", 1, "8888", "v512", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("xtn-u512-n", 1, "8888", "u512", 0, "rgb", "off", 0, 255, 0, 0, 1),
    _gal("xt-u256-l", 1, "8888", "u256", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("a-rgba", 0, "8888", "white", 0, "rgba", "rd", 1, 255, 0, 0, 1, ("sh", "d45")),
    _gal("a-rgb", 0, "8888", "white", 0, "rgb", "rd", 1, 255, 0, 0, 1, ("sh", "d45")),
    _gal("a-mod", 0, "8888", "white", 0, "mod", "rd", 1, 255, 0, 0, 1, ("sh", "d45")),
    _gal("g", 1, "5551", "self", 0, "rgb", "sa", 1, 255, 1, 1, 0, (*_GAL_LINES, "strip")),
    _gal("gn", 1, "5551", "self", 0, "rgb", "sa", 0, 255, 1, 1, 0),
    _gal("gm", 1, "5551", "self", 0, "rgb", "sa", 1, 255, 1, 1, 1, (*_GAL_LINES, "strip")),
    _gal("gd0", 1, "5551", "self", 0, "rgb", "sa", 1, 255, 1, 0, 0),
    _gal("s-off-n", 1, "5551", "self", 0, "rgb", "off", 1, 255, 0, 0, 1, (*_GAL_LINES, "strip")),
    _gal("s-off-l", 1, "5551", "self", 1, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("st-off-n", 0, "5551", "self", 0, "rgb", "off", 1, 255, 0, 0, 1),
    _gal("n-sa-a64", 0, "8888", "none", 0, "rgb", "sa", 0, 64, 0, 0, 1, ("strip", *_GAL_RULE, *_GAL_SHORT)),
    _gal("rep-c-rd", 0, "8888", "none", 0, "rgb", "rd", 1, 255, 0, 0, 1, ("sh",)),
    _gal("rep-t-u512-l", 0, "8888", "u512", 1, "rgb", "off", 1, 255, 0, 0, 1, ("d45",)),
    _gal("rep-g", 1, "5551", "self", 0, "rgb", "sa", 1, 255, 1, 1, 0, ("sh",)),
)
# Each repeat family and the family it repeats.
GE_AA_LINE_REPEATS = {"rep-c-rd": "c-rd", "rep-t-u512-l": "t-u512-l", "rep-g": "g"}
GE_AA_LINE_DRAWS: tuple[tuple[str, GeAaLineFamily, str], ...] = tuple(
    (f"{family.name}-{geom}", family, geom)
    for family in GE_AA_LINE_FAMILIES
    for geom, _points in GE_AA_LINE_GEOMS if geom in family.geoms
)
GE_AA_LINE_ROWS: tuple[tuple[str, int], ...] = (
    ("display-check", 9), ("edram", 2),
    *(row for draw, _family, _geom in GE_AA_LINE_DRAWS
      for row in ((f"{draw}-draw", GE_AA_LINE_DRAW_WORDS),
                  *((f"{draw}-w{k}", GE_AA_LINE_WINDOW_WORDS)
                    for k in range(GE_AA_LINE_WINDOW_RECORDS)))),
    ("vram-restore", 2),
)
_register_campaign_probe(GE_AA_LINE_CASE, GE_AA_LINE_TEST, GE_AA_LINE_ROWS)


def ge_aa_line_pattern(fb: str, x: int, y: int) -> int:
    """The raw pixel the CPU fills (x, y) with before every draw (rows 0..63)."""

    if fb == "8888":
        return 0x5A3C0000 | ((0xA0 + y) << 8) | ((2 * x + 1) & 0xFF)
    b = ((x >> 5) & 15) | (((y >> 5) & 1) << 4)
    return 0x8000 | (b << 10) | ((y & 31) << 5) | (x & 31)


def ge_aa_line_texel(tex: str, u: int, v: int) -> int:
    """The raw texel (u, v) of texture `tex` (the 5551 pattern for "self")."""

    if tex == "self":
        return ge_aa_line_pattern("5551", u, v)
    if tex == "white":
        return 0xFFFFFFFF
    axis = v if tex == "v512" else u
    return (0xFF000000 | (0xFF0000 if axis & 1 else 0) | (0xFF00 if axis & 2 else 0)
            | (axis & 0xFF))


def _gal_values(report: SequenceReport, case: str, count: int) -> tuple[int, ...]:
    record = report.results.get(case)
    if record is None:
        raise ProtocolError(f"{GE_AA_LINE_TEST}: no {case} record")
    values = dict(record.values)
    return tuple(int(values[f"out{i}"], 16) for i in range(count))


def ge_aa_line_window(report: SequenceReport, draw: str) -> tuple[tuple[int, ...], ...]:
    """The 16x16 window of `draw`, row by row (raw pixels; 5551 zero-extended)."""

    side = GE_AA_LINE_WINDOW[2]
    words: list[int] = []
    for k in range(GE_AA_LINE_WINDOW_RECORDS):
        words.extend(_gal_values(report, f"{draw}-w{k}", GE_AA_LINE_WINDOW_WORDS))
    return tuple(tuple(words[row * side:(row + 1) * side]) for row in range(side))


def _gal_channels(fb: str, raw: int) -> tuple[int, int, int, int]:
    if fb == "8888":
        return raw & 0xFF, (raw >> 8) & 0xFF, (raw >> 16) & 0xFF, (raw >> 24) & 0xFF
    return raw & 31, (raw >> 5) & 31, (raw >> 10) & 31, (raw >> 15) & 1


@dataclass(frozen=True)
class GeAaLinePixel:
    """One window pixel of a draw: its position, raw value and channels (8 bits, or 5 and 1)."""

    x: int
    y: int
    raw: int
    rgba: tuple[int, int, int, int]
    changed: bool           # differs from the pattern the CPU filled
    drawn: bool | None      # the stencil marker says the GE wrote it; None without the marker


def ge_aa_line_pixels(report: SequenceReport, draw: str) -> tuple[GeAaLinePixel, ...]:
    """Every pixel of `draw`'s window, decoded against its family's pattern and marker."""

    family = next(f for name, f, _g in GE_AA_LINE_DRAWS if name == draw)
    x0, y0, _side = GE_AA_LINE_WINDOW
    pixels: list[GeAaLinePixel] = []
    for dy, row in enumerate(ge_aa_line_window(report, draw)):
        for dx, raw in enumerate(row):
            x, y = x0 + dx, y0 + dy
            rgba = _gal_channels(family.fb, raw)
            drawn: bool | None = None
            if family.mark:
                drawn = rgba[3] == (GE_AA_LINE_MARK8888 if family.fb == "8888" else 0)
            pixels.append(GeAaLinePixel(x, y, raw, rgba, raw != ge_aa_line_pattern(family.fb, x, y),
                                        drawn))
    return tuple(pixels)


def ge_aa_line_coverage(report: SequenceReport, draw: str) -> tuple[tuple[int, int, int], ...]:
    """(x, y, alpha) of every drawn pixel of a coverage-readout draw (blend "rd", 8888).

    The readout writes the fragment alpha in every channel, so a drawn pixel whose R, G and B
    differ is a ProtocolError (the readout's premise failed), never a guessed alpha."""

    family = next(f for name, f, _g in GE_AA_LINE_DRAWS if name == draw)
    if family.blend != "rd" or family.fb != "8888" or not family.mark:
        raise ProtocolError(f"{GE_AA_LINE_TEST}: {draw} is not a coverage readout")
    out: list[tuple[int, int, int]] = []
    for pixel in ge_aa_line_pixels(report, draw):
        if not pixel.drawn:
            continue
        r, g, b, _a = pixel.rgba
        if not r == g == b:
            raise ProtocolError(f"{GE_AA_LINE_TEST}: {draw} pixel ({pixel.x}, {pixel.y}) reads "
                                f"0x{pixel.raw:08x}, not a grey readout")
        out.append((pixel.x, pixel.y, r))
    return tuple(out)


def ge_aa_line_sample(family: GeAaLineFamily, rgba: tuple[int, int, int, int]) -> float | None:
    """The sample position along the texture's axis (u for u512 and u256, v for v512), in texels
    with texel i covering [i, i + 1), decoded from one 8888 pixel of a RAM-texture draw.

    Nearest: the texel's centre. Bilinear between texels i and i + 1 at fraction f: i + 0.5 + f,
    where B and G are the weights of the texels with bit 0 and bit 1 set (so they give i mod 4
    and f) and R gives i to within one. None when the channels fit no texel pair."""

    r, g, b, _a = rgba
    if not family.lin:
        if (g, b) != ((0xFF if r & 2 else 0), (0xFF if r & 1 else 0)):
            return None
        return r + 0.5
    # Per residue m of i: the least-squares f from the two weight channels, the fit's error,
    # and the texel i with residue m nearest to R - f (R is i + f rounded or truncated).
    fits: list[tuple[float, float, float]] = []   # (error, distance of i from R - f, position)
    for m in range(4):
        b0, b1 = m & 1, (m + 1) & 1
        g0, g1 = (m >> 1) & 1, ((m + 1) >> 1) & 1
        num = (b - 255 * b0) * 255 * (b1 - b0) + (g - 255 * g0) * 255 * (g1 - g0)
        den = (255 * (b1 - b0)) ** 2 + (255 * (g1 - g0)) ** 2
        f = min(max(num / den, 0.0), 1.0)
        err = (b - 255 * (b0 + (b1 - b0) * f)) ** 2 + (g - 255 * (g0 + (g1 - g0) * f)) ** 2
        base = round(r - f)
        i = min((base + d for d in range(-2, 3) if (base + d) % 4 == m),
                key=lambda c: abs(c - (r - f)))
        fits.append((err, abs(i - (r - f)), i + 0.5 + f))
    least = min(fit[0] for fit in fits)
    if least > 2 * 16 ** 2:
        return None
    # Residues the weights cannot tell apart (f = 1/2 between 01|10 and 11|00) are told apart
    # by R: the fit whose texel lies nearest to R - f.
    _err, _distance, position = min((fit for fit in fits if fit[0] <= least + 2 * 3 ** 2),
                                    key=lambda fit: (fit[1], fit[0]))
    return position


def _gal_x_major(points: tuple[tuple[float, float], ...]) -> bool:
    """Whether the geometry's first segment is x-major. A 45-degree segment is y-major: in the
    2026-11-30 PSP run's private capture its texels moved one column across the line, not one row
    (the tables posted on #3325 do not show this)."""

    (ax, ay), (bx, by) = points[0], points[1]
    return abs(bx - ax) > abs(by - ay)


def _gal_line_point(points: tuple[tuple[float, float], ...], x: int, y: int) -> tuple[float, float]:
    """The point of the geometry's first segment level with pixel (x, y)'s centre along its
    major axis (y-major when |dx| <= |dy|)."""

    (ax, ay), (bx, by) = points[0], points[1]
    px, py = x + 0.5, y + 0.5
    if _gal_x_major(points):
        t = (px - ax) / (bx - ax)
    else:
        t = (py - ay) / (by - ay)
    t = min(max(t, 0.0), 1.0)
    return ax + t * (bx - ax), ay + t * (by - ay)


def ge_aa_line_minor(geom: str, x: int, y: int) -> tuple[bool, float]:
    """(x-major, d): d is the signed minor-axis distance in pixels from pixel (x, y)'s centre to
    the geometry's first segment, negative when the centre lies above (x-major) or left of
    (y-major) the line."""

    points = dict(GE_AA_LINE_GEOMS)[geom]
    lx, ly = _gal_line_point(points, x, y)
    x_major = _gal_x_major(points)
    return x_major, (y + 0.5 - ly) if x_major else (x + 0.5 - lx)


def ge_aa_line_measured_point(geom: str, x: int, y: int) -> tuple[int, int]:
    """The drawing-space point an antialiased line pixel (x, y) took its texel from on the
    2026-11-30 PSP-3000 run (#3325): the pixel's integer coordinate, not its centre, moved one
    pixel across the line on the minor axis, +1 when its centre lies above or left of the line
    (d < 0) and -1 when below, right of or exactly on it. In texels the point is P * size / 512
    on both axes, at the texture's own filter."""

    x_major, d = ge_aa_line_minor(geom, x, y)
    step = 1 if d < 0 else -1
    return (x, y + step) if x_major else (x + step, y)


def ge_aa_line_coverage_model(geom: str, x: int, y: int) -> float:
    """The coverage alpha the 2026-11-30 PSP-3000 run measured for an antialiased line pixel
    (#3325): 128 - 256 * |d|, to within 1 (the GE's own sub-pixel stepping is not modelled)."""

    return 128.0 - 256.0 * abs(ge_aa_line_minor(geom, x, y)[1])


def ge_aa_line_predictions(family: GeAaLineFamily, geom: str, x: int, y: int) -> dict[str, float]:
    """The sample position each hypothesis predicts for pixel (x, y) along the texture's axis.

    "uv": the interpolated vertex UV; "pixel": the pixel's centre in texels of the texture's own
    size; "pixel512": the pixel's centre over 512, times the texture size (PPSSPP's
    antialiased-line model, without its direction term); "screen512": as "pixel512" but from the
    screen position (drawing position plus the transform-mode offset 1792), clamped.
    "measured": ge_aa_line_measured_point, the rule the 2026-11-30 PSP run found for an
    antialiased line (the other four are the pre-run candidates; the run fitted none of them)."""

    width, height, vbase = GE_AA_LINE_TEXTURES[family.tex]
    points = dict(GE_AA_LINE_GEOMS)[geom]
    lx, ly = _gal_line_point(points, x, y)
    along_v = family.tex == "v512"
    size = height if along_v else width
    own = y + 0.5 if along_v else x + 0.5
    uv = vbase - ly if along_v else lx + 128.25
    offset = 1792.0 if family.xf else 0.0
    return {
        "uv": uv,
        "pixel": own,
        "pixel512": own * size / 512.0,
        "screen512": min((own + offset) * size / 512.0, size - 0.5),
        "measured": ge_aa_line_measured_point(geom, x, y)[1 if along_v else 0] * size / 512.0,
    }


@dataclass(frozen=True)
class GeAaLineTexelVerdict:
    """Which hypothesis every drawn pixel of a RAM-texture draw fits."""

    draw: str
    drawn: int                      # pixels the marker says the GE wrote
    undecoded: int                  # drawn pixels whose channels fit no texel pair
    fits: dict[str, int]            # hypothesis -> drawn pixels within tolerance
    residuals: dict[str, tuple[float, ...]]   # hypothesis -> measured minus predicted, per pixel
    verdict: str                    # the hypotheses every decoded pixel fits, joined by "+", or "NONE"


def ge_aa_line_texels(report: SequenceReport, draw: str) -> GeAaLineTexelVerdict:
    """Classify a RAM-texture draw (u512, v512 or u256) by where its texels come from.

    Nearest: a hypothesis fits a pixel when its predicted position lies in the texel read.
    Bilinear: when it lies within 1/16 texel (plus the 1/255 weight step) of the decoded
    position."""

    _name, family, geom = next(row for row in GE_AA_LINE_DRAWS if row[0] == draw)
    if family.tex not in ("u512", "v512", "u256") or family.blend != "off" or family.fb != "8888":
        raise ProtocolError(f"{GE_AA_LINE_TEST}: {draw} is not a RAM-texture texel draw")
    names = ("uv", "pixel", "pixel512", "screen512", "measured")
    fits = dict.fromkeys(names, 0)
    residuals: dict[str, list[float]] = {name: [] for name in names}
    drawn = undecoded = 0
    for pixel in ge_aa_line_pixels(report, draw):
        if not pixel.drawn:
            continue
        drawn += 1
        measured = ge_aa_line_sample(family, pixel.rgba)
        if measured is None:
            undecoded += 1
            continue
        for name, predicted in ge_aa_line_predictions(family, geom, pixel.x, pixel.y).items():
            if family.tex != "v512":
                predicted = predicted % 256 if predicted >= 256 else predicted
            residual = measured - predicted
            residuals[name].append(residual)
            if family.lin:
                ok = abs(residual) <= 1 / 16 + 1 / 255
            else:
                ok = int(measured) == int(predicted // 1)
            fits[name] += ok
    decoded = drawn - undecoded
    winners = [name for name in names if decoded and fits[name] == decoded]
    verdict = "+".join(winners) if winners else "NONE"
    return GeAaLineTexelVerdict(draw, drawn, undecoded, fits,
                                {k: tuple(v) for k, v in residuals.items()}, verdict)


@dataclass(frozen=True)
class GeAaLineCoverageFit:
    """A coverage readout draw against ge_aa_line_coverage_model."""

    draw: str
    pixels: tuple[tuple[int, int, int, float], ...]   # (x, y, alpha read, model alpha)
    worst: float                                      # the largest |alpha read - model alpha|
    fits: bool                                        # every drawn pixel within 1 of the model


def ge_aa_line_coverage_fit(report: SequenceReport, draw: str) -> GeAaLineCoverageFit:
    """Check a coverage readout draw (ge_aa_line_coverage) against the measured coverage model.
    Only an antialiased draw whose alpha is the coverage is in the model: a draw with 0x25 off, or
    with REPLACE RGBA (the texel alpha replaces the coverage), is refused, not reported unfit. A
    draw with no drawn pixel does not fit."""

    _name, family, geom = next(row for row in GE_AA_LINE_DRAWS if row[0] == draw)
    if not family.aa or family.tfunc == "rgba":
        raise ProtocolError(f"{GE_AA_LINE_TEST}: {draw} is outside the coverage model")
    if geom == "strip":
        raise ProtocolError(f"{GE_AA_LINE_TEST}: {draw}: the coverage model covers single segments")
    pixels = tuple((x, y, a, ge_aa_line_coverage_model(geom, x, y))
                   for x, y, a in ge_aa_line_coverage(report, draw))
    worst = max((abs(a - m) for _x, _y, a, m in pixels), default=0.0)
    return GeAaLineCoverageFit(draw, pixels, worst, bool(pixels) and worst <= 1.0)


def ge_aa_line_display_problems(report: SequenceReport) -> tuple[str, ...]:
    """Whether the run's records follow the probe's display rule (#3343): `display-check` PASS
    only for a null scanout (sceDisplayGetFrameBuf result >= 0, null address) with the GE idle,
    and every draw, window and `vram-restore` record SKIP when it or `edram` is SKIP."""

    return ge_display_rule_problems(report, GE_AA_LINE_CASE)


# The cases that record `display-check` (and, where they read it, `edram`) before they touch VRAM,
# with their registered rows. Since #3343 each draws only for a null scanout; the rule binds the
# streams of this revision (ge-raster-bounds' and ge-depth-bounds' measured XMB runs predate it,
# when word 6 was the overlap-or-unreadable flag and a null scanout refused).
GE_DISPLAY_RULE_CASES: dict[str, tuple[tuple[str, int], ...]] = {
    "ge-raster-bounds": GE_RASTER_BOUNDS_ROWS,
    "ge-depth-bounds": GE_DEPTH_BOUNDS_ROWS,
    GE_AA_LINE_CASE: GE_AA_LINE_ROWS,
}


def ge_display_rule_problems(report: SequenceReport, campaign_case: str) -> tuple[str, ...]:
    """Whether a display-checked case's records follow the #3343 display rule: `display-check`
    PASS only for a null scanout (sceDisplayGetFrameBuf result >= 0, null address) with the GE
    idle, its word 6 bit 0 the refusal the rule gives, and every later record SKIP when it, or
    `edram` where the case records one, is SKIP."""

    rows = GE_DISPLAY_RULE_CASES[campaign_case]
    gates = tuple(case for case, _count in rows[:2] if case in ("display-check", "edram"))
    record = report.results.get("display-check")
    if record is None:
        raise ProtocolError(f"{campaign_case}: no display-check record")
    values = dict(record.values)
    rc, address, _w, _f, _off, _span, flags, idle, _polls = (
        int(values[f"out{i}"], 16) for i in range(9))
    problems: list[str] = []
    rc_signed = rc - (1 << 32) if rc & 0x80000000 else rc
    refuse = not (rc_signed >= 0 and address == 0)
    if (flags & 1) != refuse:
        problems.append(f"display-check records refuse={flags & 1}, the rule gives {int(refuse)}")
    expected = "SKIP" if refuse or not idle else "PASS"
    if record.status != expected:
        problems.append(f"display-check is {record.status}, the rule gives {expected}")
    if expected == "SKIP" or any(report.results[gate].status == "SKIP" for gate in gates):
        problems += [f"{case} is not SKIP after a refused display or eDRAM check"
                     for case, _count in rows[len(gates):] if report.results[case].status != "SKIP"]
    return tuple(problems)


# The cases that write VRAM 0x110000..0x13ffff, where the XMB keeps live data (#3343), without a
# `display-check` record: each reads sceDisplayGetFrameBuf first and, unless no framebuffer is
# scanned out, records every registered record SKIP with its usual word count (all 0) and, as its
# result, the scanned-out address or the call's failed result. No record was added, so their
# measured streams (and the ge-raster and ge-rtt corpus runs) keep their registered shape.
SCANOUT_REFUSAL_CASES = ("dma-timing", "ge-raster", "ge-through-z", "ge-rtt", "ge-depth-round")


def scanout_refusal(report: SequenceReport, campaign_case: str) -> tuple[int | None, tuple[str, ...]]:
    """A refusing case's refusal value (None when the launch ran) and the stream's problems.

    The launch refused when its first record is SKIP: then every record must be SKIP with that
    record's nonzero result and all-zero words. A launch that ran has no SKIP record but a wedge
    SKIP (result 0xffffffff, ge-depth-round only, after a GE reset that left the GE busy)."""

    if campaign_case not in SCANOUT_REFUSAL_CASES:
        raise ProtocolError(f"{campaign_case!r} does not refuse a scanout without a display-check")
    spec, _counts = CAMPAIGN_PROBE_CASES[campaign_case]
    records = [report.results[case] for case in spec.semantic_cases]
    first = dict(records[0].values)
    problems: list[str] = []
    if records[0].status == "SKIP":
        refusal = int(first["result"], 16)
        if refusal == 0:
            problems.append(f"{records[0].case_id} refuses with result 0, which the rule draws for")
        for record in records:
            values = dict(record.values)
            if record.status != "SKIP" or int(values["result"], 16) != refusal:
                problems.append(f"{record.case_id} is not SKIP with the refusal 0x{refusal:08x}")
            elif any(int(value, 16) for key, value in values.items() if key.startswith("out")):
                problems.append(f"{record.case_id} carries words in a refused launch")
        return refusal, tuple(problems)
    wedge = campaign_case == "ge-depth-round"
    for record in records:
        if record.status == "SKIP" and not (wedge and int(dict(record.values)["result"], 16) == 0xFFFFFFFF):
            problems.append(f"{record.case_id} is SKIP in a launch that did not refuse")
    return None, tuple(problems)


def ge_aa_line_self_texels(report: SequenceReport, draw: str) -> tuple[tuple[int, int, int, int], ...]:
    """(x, y, u, v) for every drawn pixel of a blend-off nearest "self" draw: the framebuffer
    texel (u, v) its colour names in the 5551 pattern. The decode is total: the pattern's 15
    colour bits name every (u, v) of u 0..511, v 0..63 exactly once, so every colour names one
    texel (a colour mixed by bilinear filtering names one too; the decoder is for nearest draws)."""

    family = next(f for name, f, _g in GE_AA_LINE_DRAWS if name == draw)
    if family.tex != "self" or family.blend != "off" or family.lin or not family.mark:
        raise ProtocolError(f"{GE_AA_LINE_TEST}: {draw} is not a nearest self-texture draw")
    out: list[tuple[int, int, int, int]] = []
    for pixel in ge_aa_line_pixels(report, draw):
        if not pixel.drawn:
            continue
        r, g, b, _a = pixel.rgba
        out.append((pixel.x, pixel.y, r | ((b & 15) << 5), g | (((b >> 4) & 1) << 5)))
    return tuple(out)


def ge_aa_line_repeat_problems(report: SequenceReport) -> tuple[str, ...]:
    """The repeated draws whose window differs from the original draw's window."""

    problems: list[str] = []
    for draw, family, geom in GE_AA_LINE_DRAWS:
        original = GE_AA_LINE_REPEATS.get(family.name)
        if original is None:
            continue
        if ge_aa_line_window(report, draw) != ge_aa_line_window(report, f"{original}-{geom}"):
            problems.append(f"{draw} differs from {original}-{geom}")
    return tuple(problems)

# ge-mip (126, probe_ge_sample.c): the #1373 GE level-of-detail cells. The cells are the gm_cells
# table of the block probe_ge_sample.c shares with tests/native/hle_thread_selftest.c, in order, with
# the ge-raster record shape: one `-draw` record (9 words) and one record per window row.
GE_MIP_CELLS = (
    "c-b0", "c-b1", "c-b3", "c-b7", "c-b7f", "c-bm1", "c-b0f7", "c-b0f8", "c-b0f9", "c-b1f8",
    "cl-b0f1", "cl-b0f4", "cl-b0f8", "cl-b1fc", "cl-b6ff", "cl-b7f8", "c-max2-b4", "cl-max2-b2f8",
    "c-nomip-b3", "c-f5-b2", "c-f7-b2f8", "m3-b2", "m3-b0-4x", "a-1x", "a-2x", "a-4x", "a-8x",
    "a-16x", "a-1x5", "a-3x", "a-half", "al-1x5", "al-3x", "al-6x", "a-u4", "a-v4", "a-u4v2",
    "al-u3v2", "a-4x-b1", "a-4x-bm1", "al-2x-b0f8", "a-quad-w2", "a-quad-w1to4", "s-s1-w1",
    "s-s1-w2", "s-s1-w3", "s-s1-w4", "s-s1-w8", "s-s1-wh", "s-s2-w1", "s-s2-w4", "s-sh-w8",
    "s-s1-w2-b1", "s-s1-w2-4x", "sn-s1-w3", "s-s1-w1to8", "s-spr-s4",
    "a-quad-v16-w1to8", "a-quad-v16-w8to1", "a-quad-v8-w1to8", "a-quad-u48-w1to4",
    "a-quad-w4to1", "an-quad-w1to4", "a-quad-w1to4-bm1f8", "s-s1-w8to1", "s-s3-w1to8",
)
GE_MIP_CASES = tuple(case for cell in GE_MIP_CELLS
                     for case in (f"{cell}-draw", *(f"{cell}-r{y}" for y in GE_RASTER_ROWS)))
_register_campaign_probe(
    "ge-mip", "PSP-GE-MIP-001", {case: (9 if case.endswith("-draw") else 16) for case in GE_MIP_CASES},
)

# ge-light (139, probe_ge_sample.c): the #1732 GE lighting cells. Per specular coefficient of the
# gl_coefs table, in order: seventeen `-zN` and seventeen `-yN` records (the float bits of the
# normals' z and y, 16 samples each), then for family s (specular) and family d (powered
# diffuse) one `-draw` record (10 words: the GE wait outcome, the list length, k's float bits,
# its 24-bit command data and the light component) and seventeen `-rN` window rows.
GE_LIGHT_COEFS = ("k1", "k2", "k3p5", "k8", "k10", "k16", "k31", "k64", "k100", "k128")
GE_LIGHT_FAMILIES = ("s", "d")
GE_LIGHT_ROWS = tuple(range(17))
GE_LIGHT_CASES = tuple(
    case for coef in GE_LIGHT_COEFS
    for case in (
        *(f"{coef}-z{y}" for y in GE_LIGHT_ROWS),
        *(f"{coef}-y{y}" for y in GE_LIGHT_ROWS),
        *(case for family in GE_LIGHT_FAMILIES
          for case in (f"{family}-{coef}-draw",
                       *(f"{family}-{coef}-r{y}" for y in GE_LIGHT_ROWS))),
    )
)
_register_campaign_probe(
    "ge-light", "PSP-GE-LIGHT-001", {case: (10 if case.endswith("-draw") else 16) for case in GE_LIGHT_CASES},
)

# ge-overlap (153, probe_ge_sample.c): the #2109 GE overlap cells. Per shape of the go_shapes
# table and framebuffer format of the go_formats table, in that nesting, the ge-raster record
# shape: one `-draw` record (9 words) and one record per window row y 0..3.
GE_OVERLAP_SHAPES = ("a", "b", "ab-1p", "ab-np", "ba-1p", "aa-1p", "abc-1p", "abc-np",
                     "tab-1p", "tab-np")
GE_OVERLAP_FORMATS = ("8888", "565d", "565")
GE_OVERLAP_CELLS = tuple(f"{shape}-{fmt}" for shape in GE_OVERLAP_SHAPES
                         for fmt in GE_OVERLAP_FORMATS)
GE_OVERLAP_CASES = tuple(case for cell in GE_OVERLAP_CELLS
                         for case in (f"{cell}-draw", *(f"{cell}-r{y}" for y in GE_RASTER_ROWS)))
_register_campaign_probe(
    "ge-overlap", "PSP-GE-OVERLAP-001", {case: (9 if case.endswith("-draw") else 16) for case in GE_OVERLAP_CASES},
)

# ge-family (210, probe_ge_sample.c): the #2808 GE family cells. Per cell of the gf_cells table,
# in order, one `-draw` record (14 words) and one record per window row y 0..3; then
# `vram-restore` (2 words).
GE_FAMILY_CELLS = (
    "cu-thr-f0", "cu-thr-f1", "cu-xf-f0", "cu-xf-f1", "cu-strip-thr-f0", "cu-strip-thr-f1",
    "cu-strip-xf-f0", "cu-strip-xf-f1", "cu-fan-xf-f0", "cu-fan-xf-f1", "cu-spr-thr-f0",
    "cu-spr-thr-f1", "cu-spr-xf-f0", "cu-spr-xf-f1", "sc-sub", "sc-1px", "sc-inv-x", "rg-end",
    "rg-start", "ix-8", "ix-16", "ix-8-odd", "ix-16-odd", "ix-8-twice", "ix-none-twice",
    "ix-8-then-none", "vf-c565", "vf-c5551", "vf-c4444", "vf-xf-p8", "vf-xf-p16", "vf-thr-p8",
    "vf-xf-t8", "vf-xf-t16", "vf-xf-t8-c565-p16", "tx-8888", "tx-sw-8888", "tx-sw-565", "tx-sw-c4",
    "tx-sw-c8", "tx-sw-c16", "tx-sw-c32", "tx-c16", "tx-c16-s8", "tx-c32", "tx-c32-s8",
    "tx-c32-s16", "tx-c32-s24", "tx-dxt1-a", "tx-dxt1-b", "tx-dxt3-a", "tx-dxt3-b", "tx-dxt5-a",
    "tx-dxt5-b", "al-dxt1", "al-dxt3", "al-dxt5-a", "al-dxt5-b", "gb-in", "gb-last", "gb-edge",
    "gb-over", "gb-under", "nf-near1", "nf-near3", "nf-far1", "nf-far3", "nf-near1-c", "nf-near3-c",
    "nf-far1-c", "nf-far3-c", "nf-near1-z", "nf-far1-z", "nf-near1-zc",
    "nf-far1-zc", "ma-ad-lit", "ma-da-lit", "ma-ad-unlit", "ma-da-unlit", "ma-upd-none", "ma-upd-col",
    "sp-one", "sp-two", "sp-two-replace", "sp-one-notex", "sp-two-notex", "zb-end", "zb-room",
    "ln-long", "ln-long-back", "ln-long-slope", "eq-dxt1", "eq-dxt3", "eq-dxt5", "al-eq-dxt1",
)
GE_FAMILY_CASES = tuple(case for cell in GE_FAMILY_CELLS
                        for case in (f"{cell}-draw", *(f"{cell}-r{y}" for y in GE_RASTER_ROWS)))
_register_campaign_probe(
    "ge-family", "PSP-GE-FAMILY-001",
    {**{case: (14 if case.endswith("-draw") else 16) for case in GE_FAMILY_CASES}, "vram-restore": 2},
)

# ge-family-edges (215, probe_ge_sample.c): what the family cells left open. Per cell of the g2_cells
# table, in order, one `-draw` record (14 words), the 64x32 buffer as four `-mN` records of a nibble
# per pixel and `-px`, 64 pixels of no vertex colour; then `vram-restore` (2 words).
GE_FAMILY_EDGE_CELLS = (
    "ls-3760-up", "ls-3760-up-b", "ls-1860-up", "ls-1860-up-b", "ls-960-up", "ls-960-up-b",
    "ls-360-up", "ls-360-up-b", "ls-120-up", "ls-120-up-b", "ls-3760-dn", "ls-3760-dn-b",
    "ls-58-up", "ls-58-up-b", "ls-steep", "ls-steep-b", "ls-steep-long", "ls-steep-long-b", "lg-64",
    "lg-96", "lg-128", "lg-200", "lg-256", "lg-500", "lg-512", "lg-1000", "lg-1024", "lg-1500",
    "lg-2000", "lg-2048", "lg-3000", "lg-3600", "lg-3700", "rs-spr-0-0", "rs-spr-1-0", "rs-spr-0-1",
    "rs-spr-8-0", "rs-spr-0-4", "rs-spr-19-9", "rs-spr-24-0", "rs-spr-0-10", "rs-spr-17-0",
    "rs-spr-18-0", "rs-spr-19-0", "rs-full-8-0", "rs-full-0-4", "rs-full-16-8", "rs-tri-0-0",
    "rs-tri-19-9", "cut-n-a", "cut-n-b", "cut-n-c", "cut-n-ab", "cut-n-bc", "cut-n-ca", "cut-f-a",
    "cut-f-b", "cut-f-c", "cut-f-ab", "cut-f-bc", "cut-f-ca", "nx-plain", "nx-world", "nx-view",
    "nx-centre", "nx-offset", "nx-shade", "nx-tscale", "nx-format", "nx-twice", "nx-tris", "nx-fan",
    "nx-lines", "nx-sprite", "nx-sprite-world", "nx-list", "nx-to-through", "nx-to-xf",
)
GE_FAMILY_EDGE_CASES = tuple(case for cell in GE_FAMILY_EDGE_CELLS
                             for case in (f"{cell}-draw", *(f"{cell}-m{i}" for i in range(4)), f"{cell}-px"))
_register_campaign_probe(
    "ge-family-edges", "PSP-GE-FAMILY-002",
    {**{case: (14 if case.endswith("-draw") else 64) for case in GE_FAMILY_EDGE_CASES}, "vram-restore": 2},
)

# ge-corner-grid (217, probe_ge_sample.c): the corner rounding cells, the g3_cells table, with the records
# of ge-family-edges.
GE_CORNER_GRID_CELLS = (
    "sn-tri-xf-x-lo", "sn-tri-xf-x-hi", "sn-tri-xf-y-lo", "sn-tri-xf-y-hi", "sn-tri-thr-x-lo",
    "sn-tri-thr-x-hi", "sn-tri-thr-y-lo", "sn-tri-thr-y-hi", "sn-spr-xf-x-lo", "sn-spr-xf-x-hi",
    "sn-spr-xf-y-lo", "sn-spr-xf-y-hi", "sn-spr-thr-x-lo", "sn-spr-thr-x-hi", "sn-spr-thr-y-lo",
    "sn-spr-thr-y-hi", "sn-tri-neg-x-lo", "sn-tri-neg-x-hi", "sn-tri-neg-y-lo", "sn-tri-neg-y-hi",
    "sn-tri-c1000-x-lo", "sn-tri-c1000-x-hi", "sn-tri-c3000-x-lo", "sn-tri-c3000-x-hi",
    "sn-end-tri-xf-x-lo", "sn-end-tri-xf-x-hi", "sn-end-tri-xf-y-lo", "sn-end-tri-xf-y-hi",
    "sn-end-tri-thr-x-lo", "sn-end-tri-thr-x-hi", "sn-end-tri-thr-y-lo", "sn-end-tri-thr-y-hi",
    "sn-end-spr-xf-x-lo", "sn-end-spr-xf-x-hi", "sn-end-spr-xf-y-lo", "sn-end-spr-xf-y-hi",
    "sn-end-spr-thr-x-lo", "sn-end-spr-thr-x-hi", "sn-end-spr-thr-y-lo", "sn-end-spr-thr-y-hi",
    "sn-spr-neg-x-lo", "sn-spr-neg-x-hi", "sn-spr-c1000-x-lo", "sn-spr-c1000-x-hi",
    "sn-end-spr-neg-x-lo", "sn-end-spr-neg-x-hi", "sn-end-spr-c1000-x-lo", "sn-end-spr-c1000-x-hi",
)
GE_CORNER_GRID_CASES = tuple(case for cell in GE_CORNER_GRID_CELLS
                             for case in (f"{cell}-draw", *(f"{cell}-m{i}" for i in range(4)), f"{cell}-px"))
_register_campaign_probe(
    "ge-corner-grid", "PSP-GE-FAMILY-003",
    {**{case: (14 if case.endswith("-draw") else 64) for case in GE_CORNER_GRID_CASES}, "vram-restore": 2},
)

# ge-clut-mip (154, probe_ge_sample.c): the #2031 GE multi-CLUT mip cells. Per cell of the
# gc_cells table, in order: one `-draw` record (9 words) and the window's first row (`-r0`).
GE_CLUT_MIP_FAMILIES = ("t8-off", "t8-on", "t8-on-b40", "t4-off", "t4-on", "t4-on-small",
                        "c16-t4-on", "c16-t8-on", "t4-on-csa1", "t8-on-mask1f", "t16-on")
GE_CLUT_MIP_CELLS = (*(f"{family}-l{level}" for family in GE_CLUT_MIP_FAMILIES
                       for level in range(4)),
                     "cap32-csa16-b20", "cap32-csa16-b40", "cap16-csa16-b20")
GE_CLUT_MIP_CASES = tuple(case for cell in GE_CLUT_MIP_CELLS
                          for case in (f"{cell}-draw", f"{cell}-r0"))
_register_campaign_probe(
    "ge-clut-mip", "PSP-GE-MIP-002", {case: (9 if case.endswith("-draw") else 16) for case in GE_CLUT_MIP_CASES},
)

# sas-mix (155, probe.c): the #2135 and #2054 SAS volume, WithMix and pitch cells, every record
# 16 words except the 4-word load record. The cell names and grain counts are probe.c's
# k_sas_mix_volume, k_sas_mix_withmix and k_sas_mix_pitch tables, in order; a pitch cell writes
# eight 32-sample left-channel records per grain.
SAS_MIX_VOLUME_CELLS = ("def-m0", "def-m1", "zero", "half", "full-m1", "send-only-m1",
                        *(f"e-{side}-{edge}" for edge in ("m1000", "1001", "m1001")
                          for side in ("l", "r", "sl", "sr")),
                        "reinit")
SAS_MIX_WITHMIX_CELLS = ("unity", "half", "zero-neg", "over", "extreme", "keyed-zero",
                         "keyed-unity", "raw-unity")
SAS_MIX_PITCH_CELLS = (("vag-1000", 4), ("vag-1800", 4), ("vag-2a00", 4), ("pcm-2000", 2),
                       ("pcm-0800", 2))
SAS_MIX_CASES = (
    "sas-mix-load",
    *(f"sas-mix-v-{cell}-{part}" for cell in SAS_MIX_VOLUME_CELLS for part in ("calls", "out")),
    *(f"sas-mix-w-{cell}-{part}" for cell in SAS_MIX_WITHMIX_CELLS
      for part in ("calls", "s0", "s1", "s2")),
    *(case for cell, grains in SAS_MIX_PITCH_CELLS
      for case in (f"sas-mix-p-{cell}-calls",
                   *(f"sas-mix-p-{cell}-g{r:02x}" for r in range(8 * grains)))),
)
_register_campaign_probe(
    "sas-mix", "PSP-SAS-003", {case: (4 if case == "sas-mix-load" else 16) for case in SAS_MIX_CASES},
)

# sas-key (218, probe.c): #5651, a SAS voice whose sound is set while its key is down. The cells are
# probe.c's k_sas_key_cells table, in order; every record is 16 words but the 4-word load record.
SAS_KEY_CELLS = ("play-vag", "play-pcm", "wait-vag", "wait-core-vag")
SAS_KEY_CASES = (
    "sas-key-load",
    *(f"sas-key-{cell}-{part}" for cell in SAS_KEY_CELLS for part in ("calls", "set", "key")),
)
_register_campaign_probe(
    "sas-key", "PSP-SAS-005", {case: (4 if case == "sas-key-load" else 16) for case in SAS_KEY_CASES},
)

# sas-next (219, probe.c): #5651, what comes after a VAG set over a playing VAG. The cells are
# probe.c's k_sas_next_cells table, in order; every record is 16 words but the 4-word load record.
SAS_NEXT_CELLS = ("loop", "end")
SAS_NEXT_CASES = (
    "sas-next-load",
    *(f"sas-next-{cell}-{part}" for cell in SAS_NEXT_CELLS
      for part in ("calls", "before", "seta", "setb", "key")),
)
_register_campaign_probe(
    "sas-next", "PSP-SAS-006",
    {case: (4 if case == "sas-next-load" else 16) for case in SAS_NEXT_CASES},
)

# sas-off (220, probe.c): #5651, a key-off on a voice that is off, released, paused or without a sound. The
# cells are probe.c's k_sas_off_cells table, in order; every record is 16 words but the 4-word load record.
SAS_OFF_CELLS = ("never", "pcm", "release", "paused", "bare", "wait-core")
SAS_OFF_CASES = ("sas-off-load", *(f"sas-off-{cell}" for cell in SAS_OFF_CELLS))
_register_campaign_probe(
    "sas-off", "PSP-SAS-007", {case: (4 if case == "sas-off-load" else 16) for case in SAS_OFF_CASES},
)

# sas-rest (221, probe.c): #6094 and #5864, in run_sas_rest's order; every record is 16 words but the 4-word
# load record.
SAS_REST_ARGS = ("mode", "noise", "pitch", "simple", "revvon", "revevol", "revparam", "revtype")
SAS_REST_NOISE = (0, 1, 8, 16, 24, 32, 40, 48, 56, 63)
SAS_REST_PITCH = ("max", "one", "stop", "zero")
SAS_REST_REV = ("off", *(f"t{t}" for t in range(9)), "again")
SAS_REST_CASES = (
    "sas-rest-load",
    *(f"sas-rest-args-{group}" for group in SAS_REST_ARGS),
    *(f"sas-rest-noise-{value:02d}-{part}" for value in SAS_REST_NOISE
      for part in ("calls", *(f"s{n}" for n in range(8)))),
    "sas-rest-pause-calls", *(f"sas-rest-pause-w{n}" for n in range(6)),
    *(f"sas-rest-pitch-{cell}-{part}" for cell in SAS_REST_PITCH
      for part in ("calls", *(f"w{n}" for n in range(6)))),
    *(f"sas-rest-rev-{cell}-{part}" for cell in SAS_REST_REV
      for part in ("calls", *(f"p{n}" for n in range(8)))),
)
_register_campaign_probe(
    "sas-rest", "PSP-SAS-008", {case: (4 if case == "sas-rest-load" else 16) for case in SAS_REST_CASES},
)

# at3-calls (222, probe.c): #6094, in run_at3_calls' order; the plays are k_a3c_plays' names and decode counts.
AT3_CALLS_PLAYS = (("whole", 9), ("s-all", 28), ("s-part", 28), ("s-dry", 32), ("loop0", 12), ("loop1", 16),
                   ("loop2", 20), ("loopn", 16), ("s-loop", 42))
AT3_CALLS_CASES = (
    "at3-calls-load",
    *(f"at3-calls-{cell}" for cell in ("ids", "unset", "badid", "setdata")),
    *(f"at3-calls-{play}-{part}" for play, decodes in AT3_CALLS_PLAYS
      for part in ("open", *(f"d{n:02d}" for n in range(decodes)))),
    "at3-calls-over",
    *(f"at3-calls-reinit{n}" for n in range(8)),
)
_register_campaign_probe(
    "at3-calls", "PSP-AT3-004", {case: (2 if case == "at3-calls-load" else 16) for case in AT3_CALLS_CASES},
)

# at3-starts (295, probe.c): #5634 and #5685, in run_at3_starts' order; k_a3s_plays' names and decode counts, then
# k_a3s_fits' names.
AT3_STARTS_PLAYS = (
    ("w-f8-1024", 8), ("w-f8-0", 8), ("w-f4", 8), ("w-f12-1024-1208", 8), ("w-f12-1208-1024", 8),
    ("w-f12-1024-1024", 8), ("w-f12-1024-2500", 8), ("w-f12-2500-1024", 8), ("w-f12-0-1208", 8),
    ("w-f12-1024-0", 8), ("w-f12-500-1024", 8), ("w-f12-1024-500", 8), ("w-f16-1024-1208", 8), ("w-f8-500", 8),
    ("w-none", 8), ("k-f8-1024", 2), ("k-f4", 2), ("k-f12-1024-1208", 2), ("k-f8-500", 2), ("l-f8-1024", 15),
    ("l-f8-0", 15), ("l-f4", 15), ("l-f12-1024-1208", 15), ("l-f12-1208-1024", 15), ("s-f8-1024", 23),
    ("s-f4-0", 23), ("s-f4-1024", 23), ("s-f12-1024", 23), ("s-f12-1208", 23), ("p-f8-2048", 7), ("p-f4", 7),
    ("p-f12-2048-2232", 7), ("p-f12-2232-2048", 7), ("p-l-f8-2048", 12), ("p-l-f4", 12),
    ("p-l-f12-2048-2232", 12),
)
AT3_STARTS_FITS = (
    "f8-1024", "f8-0", "f4", "f12-1024-1208", "f12-1208-1024",
    "f12-1024-2500", "f12-2500-1024", "f12-0-1208", "f12-1024-0", "p-f8-2048",
    "p-f4", "p-f12-2048-2232", "p-f12-2232-2048",
)
_register_campaign_probe(
    "at3-starts", "PSP-AT3-005",
    {"at3-starts-load": 3, "at3-starts-ref": 7,
     **{f"at3-starts-{play}-{part}": 16 for play, decodes in AT3_STARTS_PLAYS
        for part in ("open", *(f"d{n:02d}" for n in range(decodes)))},
     **{f"at3-starts-fit-{shape}": 7 for shape in AT3_STARTS_FITS}},
)

# at3-refusals (297, probe.c): #5930, #5634 and #5685, in run_at3_refusals' order; k_a3r_pieces, then k_a3r_plays'
# names, decode counts and whether the cell sets a second buffer.
AT3_REFUSALS_PIECES = (8, 12, 20, 43, 44, 51, 52, 60, 68, 76, 100, 135, 136, 143, 144, 145, 447, 448, 1055, 1056)
AT3_REFUSALS_PLAYS = (
    ("r-riff-f1", 12, False), ("r-riff-f3", 12, False), ("r-riff-head", 12, False), ("r-riff-1", 12, False),
    ("r-riff-more", 12, False), ("r-riff-s", 17, False), ("r-data-f1", 13, False), ("r-data-f1-short", 12, False),
    ("t-loop", 20, True), ("t-marked", 20, True), ("t-none", 16, False), ("t-lower", 20, True),
    ("t-raise", 20, True), ("e-loop", 22, False), ("b-none", 9, False), ("b-i0-1024", 9, False),
    ("b-z0-1024", 9, False), ("b-z0-955", 9, False), ("b-z0-954", 9, False), ("b-z0-500", 9, False),
    ("b-i0-500", 9, False), ("b-z1-1024", 9, False), ("b-z3-1024", 9, False), ("b-i3-1024", 9, False),
)
_register_campaign_probe(
    "at3-refusals", "PSP-AT3-006",
    {"at3-refusals-load": 3, "at3-refusals-ref": 7,
     **{f"at3-refusals-piece-{size}": 8 for size in AT3_REFUSALS_PIECES},
     "at3-refusals-kept": 16,
     **{f"at3-refusals-{play}-{part}": (12 if part == "after" else 16) for play, decodes, second in AT3_REFUSALS_PLAYS
        for part in ("open", *(("second",) if second else ()), *(f"d{n:02d}" for n in range(decodes)), "after")}},
)

# audio-chan (223, probe.c): #6094, in run_audio_chan's order.
AUDIO_CHAN_CASES = tuple(f"audio-chan-{cell}" for cell in ("free", "config", "volume", "len", "busy", "time", "end"))
_register_campaign_probe("audio-chan", "PSP-HLE-AUDIO-CHAN-001", dict.fromkeys(AUDIO_CHAN_CASES, 16))
# audio-calls (300, probe.c): #2807, in run_audio_calls' order.
AUDIO_CALLS_CASES = tuple(f"auc-{cell}" for cell in (
    "free", "free-more", "reserve", "reserve-args", "reserve-more", "volume", "volume-more", "null", "busy",
    "wait", "wait-ended", "oneshot", "oneshot-play", "out2-free", "out2-held", "out2-play", "src-args",
    "src-held"))
_register_campaign_probe("audio-calls", "PSP-HLE-AUDIO-CALLS-001", dict.fromkeys(AUDIO_CALLS_CASES, 16))

# sas-rev and sas-rev-set (224 and 225, probe.c): #3413 and #5864, in run_sas_rev's order. A cell has 16 words, a piece
# of the packed sample stream 64.
SAS_REV_CELLS = ("off", *(f"t{t}-{side}" for t in (0, 1, 2, 6, 7, 8, 4, 3, 5) for side in "lr"))
SAS_REV_STREAM_RECORDS = 1200
SAS_REV_SET_CELLS = (
    *(f"t{t}-d{delay:03d}-f{feedback:03d}" for t in (6, 7)
      for delay in (0, 1, 32, 64, 127) for feedback in (0, 64, 127) if (delay, feedback) != (64, 64)),
    *(f"t{t}-any-{end}" for t in (0, 1, 2, 3, 4, 5, 8) for end in ("low", "high")),
    "evol-half", "evol-left", "evol-one",
    *(f"switch-{kind}-{on}" for kind in ("t0", "off") for on in ("none", "dry", "wet", "both")),
    "later-t0", "later-t4", "later-t6", "small-t0", "small-t4", "level-t0", "level-t4", "level-t8",
    "again-t4", "other-t4", "dry-t4", "loud-t0",
    *(f"noise-{value:02d}" for value in range(63, -1, -1)),
)
SAS_REV_SET_STREAM_RECORDS = 640

# sas-voice (226): one voice without an effect, in the same form, with a record of heights beside each cell.
SAS_VOICE_CELLS = (
    "vag-p1000", "vag-p0333", "vag-p0800", "vag-p0fff", "vag-p1001", "vag-p1800", "vag-p2a00", "vag-p3abc",
    "vag-p4000", "pcm-p1000", "pcm-p0555", "pcm-p0c00", "pcm-p1800", "once-vag-p1000", "once-vag-p0555",
    "once-vag-p1800", "once-pcm-p1000", "once-pcm-p0c00", "volume-odd", "volume-small", "volume-height",
    "curve-bent", "curve-exp-attack", "curve-exp-falls", "curve-rise-exp-release", "curve-direct", "curve-p1",
    "pause", "pause-flat", "pause-release", "off", "again-in-release", "again-at-once", "again-after-end",
    "pitch", "volume", "sound-vag", "sound-pcm", "sound-over-pcm", "two-flat", "two-noise",
)
SAS_VOICE_STREAM_RECORDS = 832

# sas-effect (302): the effect after each of its calls, in the form of sas-rev.
SAS_EFFECT_CELLS = (
    "fresh-type", "fresh-von", "fresh-evol", "loud", "evol-once", "evol-twice", "evol-von", "evol-type",
    "evol-param", "evol-init", "evol-grains", "evol-before", "wet-once", "wet-twice", "wet-evol", "wet-type",
    "wet-grains", "init-echo", "init-dry", "param-later", "evol-later", "raw", "two-loud", "send-odd",
)
SAS_EFFECT_STREAM_RECORDS = 480


def _sas_rev_counts(case: str, cells: Sequence[str], stream_records: int) -> dict[str, int]:
    return {f"{case}-load": 4, **{f"{case}-{cell}": 16 for cell in cells},
            **{f"{case}-s{n:04d}": 64 for n in range(stream_records)}}


_register_campaign_probe("sas-rev", "PSP-SAS-009", _sas_rev_counts("sas-rev", SAS_REV_CELLS, SAS_REV_STREAM_RECORDS))
_register_campaign_probe(
    "sas-rev-set", "PSP-SAS-010", _sas_rev_counts("sas-rev-set", SAS_REV_SET_CELLS, SAS_REV_SET_STREAM_RECORDS)
)
_register_campaign_probe(
    "sas-effect", "PSP-SAS-013", _sas_rev_counts("sas-effect", SAS_EFFECT_CELLS, SAS_EFFECT_STREAM_RECORDS)
)
_register_campaign_probe("sas-voice", "PSP-SAS-012", {
    "sas-voice-load": 4,
    **{f"sas-voice-{cell}{part}": count for cell in SAS_VOICE_CELLS for part, count in (("", 16), ("-h", 64))},
    **{f"sas-voice-s{n:04d}": 64 for n in range(SAS_VOICE_STREAM_RECORDS)},
})

# sas-end (235, probe.c): #6094, when the SAS end flags change. The cells are probe.c's k_sas_end_cells table, in
# order; every record is 16 words but the 4-word load record.
SAS_END_CELLS = ("key", "again", "quick", "vag", "pcm", "pause", "set", "mix", "voices", "bare")
SAS_END_CASES = ("sas-end-load", *(f"sas-end-{cell}" for cell in SAS_END_CELLS))
_register_campaign_probe(
    "sas-end", "PSP-SAS-011", {case: (4 if case == "sas-end-load" else 16) for case in SAS_END_CASES},
)


def sas_rev_frames(words: Sequence[int], start_bit: int, frames: int) -> list[tuple[int, int]]:
    """Unpacks ``frames`` stereo frames from the sample stream of sas-rev, sas-rev-set or sas-voice (see run_sas_rev)."""
    bit = start_bit

    def take(count: int) -> int:
        nonlocal bit
        value = 0
        for _ in range(count):
            if bit >= len(words) * 32:
                raise ProtocolError("sas-rev: the sample stream ends inside a cell")
            value = value << 1 | (words[bit // 32] >> (31 - bit % 32)) & 1
            bit += 1
        return value

    out: list[tuple[int, int]] = []
    while len(out) < frames:
        width = take(5)
        if width == 17:
            out.extend([(0, 0)] * (32 * (take(8) + 1)))
            continue
        sides = []
        for side in range(2):
            if side:
                width = take(5)
            if width > 16:
                raise ProtocolError(f"sas-rev: a sample cannot have {width} bits")
            raw = [take(width) for _ in range(32)]
            sides.append([value - (1 << width) if width and value >> (width - 1) else value for value in raw])
        out.extend(zip(*sides, strict=True))
    if len(out) != frames:
        raise ProtocolError("sas-rev: a run of silence goes past the cell")
    return out
# sas-atrac3 (227, probe.c): #322's ATRAC3 voices in SAS, every record 32 words except the 5-word
# load record. The refusal names and the runs (name, grains run, grains whose samples are recorded)
# are probe.c's k_sa3_refusals and k_sa3_runs tables, in order.
SAS_ATRAC3_REFUSALS = ("voice", "state", "twice", "other", "queue", "unbound", "vag", "playing",
                       "reinit", "stereo", "atrac")
SAS_ATRAC3_RUNS = (("plain", 40, 16), ("delay", 40, 4), ("short", 40, 0), ("p0800", 72, 4),
                   ("p1800", 28, 4), ("pause", 44, 0), ("off-on", 52, 0), ("on-on", 44, 0),
                   ("on-end", 48, 0), ("whole", 88, 0), ("stream", 88, 0), ("late", 88, 0))
SAS_ATRAC3_CASES = (
    "sas-at3-load",
    *(f"sas-at3-ctx-{when}-{half}" for when in ("set", "bind", "core1", "core8", "unset")
      for half in "ab"),
    *(f"sas-at3-r-{group}" for group in SAS_ATRAC3_REFUSALS),
    "sas-at3-dec-calls",
    *(f"sas-at3-dec-p{r:02x}" for r in range(64)),
    *(case for run, grains, pcm in SAS_ATRAC3_RUNS
      for case in (f"sas-at3-{run}-calls",
                   *(f"sas-at3-{run}-g{r:02x}" for r in range(grains // 4)),
                   *(f"sas-at3-{run}-p{r:02x}" for r in range(4 * pcm)))),
)
_register_campaign_probe(
    "sas-atrac3", "PSP-SAS-004",
    {case: (5 if case == "sas-at3-load" else 32) for case in SAS_ATRAC3_CASES},
    terminal_case="sas-at3-done",
)

# sas-adsr (152, probe.c): the #1296 envelope heights. probe.c's k_sas_adsr_pairs (9 SimpleADSR
# pairs, 1024 grains each), k_sas_adsr_mode_rows (32 SetADSRmode rows, 16 grains each) and
# k_sas_adsr_runs (name and on + off grains), in order; heights are 16 per record.
SAS_ADSR_PAIR_COUNT = 9
SAS_ADSR_PAIR_GRAINS = 1024
SAS_ADSR_MODE_ROW_COUNT = 32
SAS_ADSR_RUNS = (("expatk", 80), ("expatk-g64", 160), ("bound", 32), ("bound-half", 32),
                 ("g64-p1", 160), ("g64-p2", 160))
SAS_ADSR_CASES = (
    "sas-adsr-load",
    *(case for pair in range(SAS_ADSR_PAIR_COUNT)
      for case in (f"sas-adsr-p{pair}-calls",
                   *(f"sas-adsr-p{pair}-h{row:02x}" for row in range(SAS_ADSR_PAIR_GRAINS // 16)))),
    *(case for row in range(SAS_ADSR_MODE_ROW_COUNT)
      for case in (f"sas-adsr-m{row:02d}-calls", f"sas-adsr-m{row:02d}-h")),
    *(case for name, grains in SAS_ADSR_RUNS
      for case in (f"sas-adsr-{name}-calls", *(f"sas-adsr-{name}-h{row:02x}" for row in range(grains // 16)))),
)
_register_campaign_probe(
    "sas-adsr", "PSP-SAS-002", {case: (4 if case == "sas-adsr-load" else 11
            if case.startswith("sas-adsr-p") and case.endswith("-calls") else 16)
     for case in SAS_ADSR_CASES},
)

# vcodec-words (160, probe.c): the #286 (W-LLE-1) Media Engine boundary words. The fixed sequence
# run_vcodec_words emits on every path (a call that was not made keeps its record's shape, status
# SKIP): the load record; for codec type 0 the zero-filled context through Open, GetEDRAM, Init
# and SetMemory (three 32-word chunks of the 96-word context each) and its teardown; per picture
# input (grey, one, d480, d464) the sceMpegCreate context, three decoded access units with their
# output structs and band summaries, the first picture's bands for d480 and d464 in 120-word chunks, for d480 the
# CscInit and CscAvc cells (four pixel modes, the first 8192 bytes of each in 128-word chunks) and
# the teardown; the type 1 cells, after the decode contexts because type 1's Open is refused on a
# PSP-3000 (boot 149); the five CheckNeedMem cells; the unload record. Every step record is 34
# words (return, microseconds, 32 context words).
VCODEC_STEP_WORDS = 34
VCODEC_CHUNK_WORDS = 120
# Chunk records per band: 4 luma bands of 32640 bytes and 4 chroma bands of 16320 bytes.
VCODEC_BAND_CHUNKS = (68, 68, 68, 68, 34, 34, 34, 34)
VCODEC_CSC_CHUNKS = 16
VCODEC_CSC_CHUNK_WORDS = 128
VCODEC_AUS = 3
VCODEC_AU_ROWS = (("ctx", VCODEC_STEP_WORDS), ("b2", 32), ("yuv", 48), ("b3", 32), ("sei", 48),
                  ("bands", 32))
VCODEC_AC_CELLS = ("1000", "1001", "1002", "1000-p5c5c", "1000-p5c28")


def _vcodec_type_rows(codec_type: int) -> tuple[tuple[str, int], ...]:
    rows: list[tuple[str, int]] = []
    for step in ("open", "edram", "init", "setmem"):
        rows.extend((f"vc-t{codec_type}-{step}-c{chunk}", VCODEC_STEP_WORDS) for chunk in range(3))
    rows.extend((f"vc-t{codec_type}-{step}", VCODEC_STEP_WORDS) for step in ("stop", "release", "delete"))
    return tuple(rows)


def _vcodec_decode_rows(tag: str, with_csc: bool) -> tuple[tuple[str, int], ...]:
    rows: list[tuple[str, int]] = [(f"vc-{tag}-input", 9)]
    rows.extend((f"vc-{tag}-{step}", VCODEC_STEP_WORDS) for step in ("open", "edram", "init", "setmem"))
    for au in range(VCODEC_AUS):
        rows.extend((f"vc-{tag}-a{au}-{name}", words) for name, words in VCODEC_AU_ROWS)
    if tag in ("d480", "d464"):
        rows.append((f"vc-{tag}-source", 1))
        for band, chunks in enumerate(VCODEC_BAND_CHUNKS):
            rows.extend((f"vc-{tag}-a0-b{band}-c{chunk:02d}", VCODEC_CHUNK_WORDS)
                        for chunk in range(chunks))
    if with_csc:
        rows.extend((("vc-csc-init", 2), ("vc-csc-struct", 15)))
        for mode in range(4):
            rows.append((f"vc-csc-m{mode}", 10))
            rows.extend((f"vc-csc-m{mode}-d{chunk:02d}", VCODEC_CSC_CHUNK_WORDS)
                        for chunk in range(VCODEC_CSC_CHUNKS))
        rows.append(("vc-csc-modes", 2))
    rows.extend((f"vc-{tag}-{step}", VCODEC_STEP_WORDS) for step in ("stop", "release", "delete"))
    return tuple(rows)


VCODEC_WORDS_ROWS = (
    ("vc-load", 5),
    *_vcodec_type_rows(0),
    *_vcodec_decode_rows("grey", False),
    *_vcodec_decode_rows("one", False),
    *_vcodec_decode_rows("d480", True),
    *_vcodec_decode_rows("d464", False),
    *_vcodec_type_rows(1),
    *((f"vc-ac-{cell}", 67) for cell in VCODEC_AC_CELLS),
    ("vc-unload", 5),
)
_register_campaign_probe(
    "vcodec-words", "PSP-VCODEC-001", VCODEC_WORDS_ROWS,
    fail_optional_fields={"vc-csc-struct": {"result"}},
)

# ge-weight (157, probe_ge_sample.c): the #343 weighted-vertex cells. Per cell of the gw_cells
# table, in order: one `-draw` record (10 words: the GE wait outcome, the list length, the vertex
# type, the vertex size and the weight count) and seventeen `-rN` window rows.
GE_WEIGHT_CELLS = ("f32-w1", "u8-w1", "u16-w1", "u8-hi", "u16-hi", "f32-neg", "f32-c1",
                   *(f"f32-c{count}" for count in range(3, 9)), "u8-c3", "u8-c5", "u16-c3")
GE_WEIGHT_CASES = tuple(case for cell in GE_WEIGHT_CELLS
                        for case in (f"{cell}-draw", *(f"{cell}-r{y}" for y in range(17))))
_register_campaign_probe(
    "ge-weight", "PSP-GE-WEIGHT-001", {case: (10 if case.endswith("-draw") else 16) for case in GE_WEIGHT_CASES},
)

# ge-rtt (158, probe_ge_sample.c): the #343 render-to-texture cells. Per cell of the grt_cells
# table, in order: one `-draw` record (10 words: the GE wait outcome, the list length, T's format
# word, the SAMPLE count and the operation mask), one `-t0` record (T's first row, 16 words) and
# twelve `-rN` window rows.
GE_RTT_CELLS = ("cpu", "flush", "noflush", "warm-noflush", "warm-flush", "warm-texsync",
                "warm-both", "565-flush", "565-warm-noflush")
GE_RTT_CASES = tuple(case for cell in GE_RTT_CELLS
                     for case in (f"{cell}-draw", f"{cell}-t0", *(f"{cell}-r{y}" for y in range(12))))
_register_campaign_probe(
    "ge-rtt", "PSP-GE-RTT-001", {case: (10 if case.endswith("-draw") else 16) for case in GE_RTT_CASES},
)

# ge-tex-cache (280, probe_ge_sample.c): s_tc_cells in order; each cell's lists and stores, what its second
# picture shows, and the map of its old texels.
GE_TEX_CACHE_CELLS = (
    "ram-next-bare", "ram-next-addr", "ram-next-swap", "ram-next-flush", "ram-next-sync", "ram-next-o1",
    "ram-next-o2", "ram-next-o4", "ram-next-o8", "ram-next-o16", "ram-next-wait", "vram-next-bare",
    "vram-next-addr", "vram-next-swap", "vram-next-flush", "vram-next-sync", "vram-next-o1", "vram-next-o2",
    "vram-next-o4", "vram-next-o8", "vram-next-o16", "ram-next-cw-bare", "ram-next-cw-flush",
    "ram-next-cn-bare", "ram-next-cn-flush", "vram-next-cw-bare", "vram-next-cw-flush", "vram-next-cn-bare",
    "vram-next-cn-flush", "big-ram-next-bare", "big-ram-next-flush", "big-vram-next-bare",
    "big-vram-next-flush", "clut-next-bare", "clut-next-load", "clut-next-flush", "clut-next-both",
    "clut-next-addr", "clut-next-cw-load", "clut-next-cn-load", "clut-vram-next-bare",
    "clut-vram-next-load", "t8-next-bare", "t8-next-flush", "rtt-next-bare", "rtt-next-addr",
    "rtt-next-flush", "over-cold-next-bare", "over-cold-next-flush", "over-warm-next-bare",
    "over-warm-next-flush", "xfer-next-bare", "xfer-next-flush", "rtt-same-bare", "rtt-same-flush",
    "over-cold-same-bare", "over-cold-same-flush", "over-warm-same-bare", "over-warm-same-flush",
    "xfer-same-bare", "xfer-same-flush", "ram-same-bare", "ram-same-addr", "ram-same-swap",
    "ram-same-flush", "ram-same-sync", "ram-same-o1", "ram-same-o2", "ram-same-o4", "ram-same-o8",
    "ram-same-o16", "vram-same-bare", "vram-same-addr", "vram-same-swap", "vram-same-flush",
    "vram-same-sync", "vram-same-o1", "vram-same-o2", "vram-same-o4", "vram-same-o8", "vram-same-o16",
    "ram-same-cw-bare", "ram-same-cn-flush", "big-ram-same-bare", "big-ram-same-flush",
    "big-vram-same-bare", "line-one", "line-row", "line-col", "line-swz", "line-vram", "k1-o1", "k1-o2",
    "k1-o4", "k1-o8", "k1-o16", "clut-same-bare", "clut-same-load", "clut-same-flush", "clut-same-both",
    "clut-same-addr", "t8-same-bare", "t8-same-flush",
)
# ge-tex-cache-2 (281, the same file): the cache's size and lines. Each cell's counts, and the map of its old texels.
GE_TEX_CACHE_2_CELLS = (
    *(f"cap-{n}" for n in range(8, 17)), *(f"capv-{n}" for n in range(11, 14)), *(f"cap1-{n}" for n in range(9, 16)),
    "lru", "alias-2", "alias-4", "alias-8",
    "as-8888-565", "as-8888-t8", "as-565-8888", "as-t8-8888", "as-t8-t4", "as-width", "as-swz", "as-size",
    "ctx-second", "ctx-first", "ctx-between", "ctx-none",
    *(f"{fmt}-{read}" for fmt in ("t4", "t8", "t16", "t32", "565", "dxt1", "dxt3", "dxt5")
      for read in ("one", "o4", "o8", "o12", "o16")),
    *(f"xf-{behind}-{run}" for run in range(8) for behind in ("flush", "sync-flush", "flush-sync", "nop-flush")),
)
_register_campaign_probe(
    "ge-tex-cache-2", "PSP-GE-TEXCACHE-002",
    {f"{cell}{part}": count for cell in GE_TEX_CACHE_2_CELLS for part, count in (("", 16), ("-old", 64))},
)
_register_campaign_probe(
    "ge-tex-cache", "PSP-GE-TEXCACHE-001",
    {f"{cell}-{part}": count for cell in GE_TEX_CACHE_CELLS for part, count in (("draw", 16), ("tex", 8), ("old", 64))},
)

_register_campaign_probe(
    GE_SOLID_TRIANGLE_CASE, GE_SOLID_TRIANGLE_TEST,
    ((f"{GE_SOLID_TRIANGLE_CASE}-guard", 16), (f"{GE_SOLID_TRIANGLE_CASE}-input", 16),
     (f"{GE_SOLID_TRIANGLE_CASE}-draw", 4), (f"{GE_SOLID_TRIANGLE_CASE}-restore", 2),
     *((f"{GE_SOLID_TRIANGLE_CASE}-r{row}", 16) for row in range(16))),
)

# The `-guard` record of solid-triangle-8888-v1, written before the probe decides: the fifteen
# words it read (sceGeEdramGetSize, sceGeEdramGetAddr, sceGeDrawSync(1); sceDisplayGetMode's
# result, mode, width and height; then sceDisplayGetFrameBuf's result, address, stride and
# format for the immediate and for the next-frame slot) and its verdict word. Verdict bits 0-3
# are the four conditions (EDRAM size, EDRAM base, GE idle, scanout clear of EDRAM [0,1024));
# the probe draws only when all four are set. Bit 4 says the display mode is the LCD at
# 480 by 272; bits 8-11 and 12-15 are the two slots' classes. The functions below are the
# probe's solid_slot_class and solid_guard_verdict again; tools/test_psp_oracle.py runs the
# probe's own text on the host and holds the two to one decision table.
GE_SOLID_GUARD_WORDS = 16
GE_SOLID_GUARD_ALL = 0xF
(GE_SOLID_SLOT_UNKNOWN, GE_SOLID_SLOT_ABSENT, GE_SOLID_SLOT_DISJOINT,
 GE_SOLID_SLOT_OVERLAP) = range(4)


def ge_solid_triangle_slot_class(result: int, address: int, stride: int, pixel_format: int) -> int:
    """Class of one scanout slot: unknown, no framebuffer, clear of the target, or over it."""
    if result != 0:
        return GE_SOLID_SLOT_UNKNOWN
    if address == 0:
        return GE_SOLID_SLOT_ABSENT
    physical = address & 0xBFFFFFFF
    if (not 0x04000000 <= physical < 0x04200000 or not 480 <= stride <= 2048
            or stride & (stride - 1) or pixel_format > 3):
        return GE_SOLID_SLOT_UNKNOWN
    offset = physical - 0x04000000
    if stride * 272 * (4 if pixel_format == 3 else 2) > 0x00200000 - offset:
        return GE_SOLID_SLOT_UNKNOWN
    return GE_SOLID_SLOT_DISJOINT if offset >= 1024 else GE_SOLID_SLOT_OVERLAP


def ge_solid_triangle_guard_verdict(words: Sequence[int]) -> int:
    """The verdict word that follows from the fifteen values of a `-guard` record."""
    if len(words) != GE_SOLID_GUARD_WORDS - 1 or any(not 0 <= word <= 0xffffffff for word in words):
        raise ProtocolError(f"{GE_SOLID_TRIANGLE_CASE}: a guard record has fifteen packed values")
    size, base, ge_state, mode_result, mode, width, height = words[:7]
    slot0 = ge_solid_triangle_slot_class(*words[7:11])
    slot1 = ge_solid_triangle_slot_class(*words[11:15])
    mode_known = (mode_result, mode, width, height) == (0, 0, 480, 272)
    scanout = mode_known and slot0 == slot1 and slot0 in (GE_SOLID_SLOT_ABSENT,
                                                           GE_SOLID_SLOT_DISJOINT)
    return (int(size == 0x00200000) | int(base == 0x04000000) << 1 | int(ge_state == 0) << 2
            | int(scanout) << 3 | int(mode_known) << 4 | slot0 << 8 | slot1 << 12)


def ge_solid_triangle_readback(sequence: SequenceReport) -> bytes:
    """Check the exact command case and reconstruct its 1 KiB raw rectangle."""
    if sequence.spec.test_id != GE_SOLID_TRIANGLE_TEST or not sequence.complete or not sequence.all_passed:
        raise ProtocolError(f"{GE_SOLID_TRIANGLE_CASE}: need the complete passing pixel stream")

    def record(suffix: str, count: int, expected_result: int = 0) -> tuple[int, ...]:
        record_id = f"{GE_SOLID_TRIANGLE_CASE}-{suffix}"
        values = dict(sequence.results[record_id].values)
        result = int(values["result"], 0)
        words = tuple(int(values[f"out{i}"], 0) for i in range(count))
        if result != expected_result or any(not 0 <= word <= 0xffffffff for word in words):
            raise ProtocolError(f"{record_id}: invalid result or packed word")
        return words

    if record("input", 16) != ge_solid_triangle_input_words():
        raise ProtocolError(f"{GE_SOLID_TRIANGLE_CASE}: declaration or GE prestate digest differs")
    guard = record("guard", GE_SOLID_GUARD_WORDS)
    if guard[-1] != ge_solid_triangle_guard_verdict(guard[:-1]):
        raise ProtocolError(
            f"{GE_SOLID_TRIANGLE_CASE}: guard verdict does not follow from its values")
    if guard[-1] & GE_SOLID_GUARD_ALL != GE_SOLID_GUARD_ALL:
        raise ProtocolError(
            f"{GE_SOLID_TRIANGLE_CASE}: EDRAM, GE or scanout guard was not satisfied")
    qid, list_state, draw_state, initial_nonzero = record("draw", 4)
    if initial_nonzero != 0:
        raise ProtocolError(f"{GE_SOLID_TRIANGLE_CASE}: initial framebuffer was not zero")
    if qid >= 0x80000000 or list_state != 0 or draw_state != 0:
        raise ProtocolError(f"{GE_SOLID_TRIANGLE_CASE}: list and GE must be done")
    if record("restore", 2) != (0, 0):
        raise ProtocolError(f"{GE_SOLID_TRIANGLE_CASE}: VRAM or GE context restoration failed")
    return b"".join(word.to_bytes(4, "little")
                    for row in range(16) for word in record(f"r{row}", 16, row))


# The #343 GE pixel corpus (tests/fixtures/psp_oracle/ge_corpus.json, `probe_runs`) carries the measured
# results of these three probes. Per probe: its test id, its cells in stream order, and the record
# suffixes the corpus keeps for each cell. A `-draw` record holds the GE wait outcome and timings and
# is not kept, except the ge-raster window digest the PSP computed, which must equal the digest of
# the kept rows. The window digest is FNV-1a 64 over the `-rN` rows' words, low byte first, as
# gr_digest in probe_ge_sample.c computes it.
GE_CORPUS_PROBES: dict[str, tuple[str, tuple[str, ...], tuple[str, ...]]] = {
    "ge-raster": ("PSP-GE-RASTER-001", GE_RASTER_CELLS, tuple(f"r{y}" for y in GE_RASTER_ROWS)),
    "ge-weight": ("PSP-GE-WEIGHT-001", GE_WEIGHT_CELLS, tuple(f"r{y}" for y in range(17))),
    "ge-rtt": ("PSP-GE-RTT-001", GE_RTT_CELLS, ("t0", *(f"r{y}" for y in range(12)))),
}
GE_CORPUS_ROW_WORDS = 16


def ge_window_fnv1a64(rows: Iterable[str]) -> str:
    """FNV-1a 64 over corpus rows (space-separated 8-digit hex words), each word low byte first."""

    digest = 0xCBF29CE484222325
    for row in rows:
        for word_text in row.split(" "):
            word = int(word_text, 16)
            for shift in (0, 8, 16, 24):
                digest ^= (word >> shift) & 0xFF
                digest = (digest * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return f"0x{digest:016x}"


def ge_corpus_cells(sequence: SequenceReport, probe_case: str) -> list[dict[str, Any]]:
    """The corpus cells of one complete, all-PASS stream of a GE corpus probe.

    Raises ProtocolError when the stream is partial, has a record that did not pass, or (ge-raster)
    reports a window digest its own rows do not give.
    """

    try:
        test_id, cells, suffixes = GE_CORPUS_PROBES[probe_case]
    except KeyError as exc:
        raise ProtocolError(f"{probe_case!r} is not a GE corpus probe") from exc
    if sequence.spec.test_id != test_id:
        raise ProtocolError(f"{probe_case}: stream test_id {sequence.spec.test_id} is not {test_id}")
    if not sequence.complete or not sequence.all_passed:
        raise ProtocolError(f"{test_id}: the corpus takes only a complete stream whose records all PASS")
    corpus_cells: list[dict[str, Any]] = []
    for cell in cells:
        records = []
        for suffix in suffixes:
            case_id = f"{cell}-{suffix}"
            values = dict(sequence.results[case_id].values)
            words = " ".join(f"{int(values[f'out{i}'], 0):08x}" for i in range(GE_CORPUS_ROW_WORDS))
            records.append({"case_id": case_id, "words": words})
        digest = ge_window_fnv1a64(
            record["words"] for record, suffix in zip(records, suffixes, strict=True) if suffix.startswith("r"))
        if probe_case == "ge-raster":
            draw = dict(sequence.results[f"{cell}-draw"].values)
            reported = f"0x{(int(draw['out8'], 0) << 32) | int(draw['out7'], 0):016x}"
            if reported != digest:
                raise ProtocolError(
                    f"{test_id}: {cell} reports window digest {reported} but its rows give {digest}")
        corpus_cells.append({"cell": cell, "window_fnv1a64": digest, "records": records})
    return corpus_cells

# module-start (124, probe_module_start.c): the module_start thread cell. A fixed-shape
# stream of raw words: module_start's own sceKernelReferThreadStatus (return code and the
# 26-word SceKernelThreadInfo), the user-partition free sizes before and after the helper
# thread is created, the helper's creation, the helper's later refer-status of module_start's
# thread id, the free sizes after a 50 ms sleep, the sceKernelGetThreadmanIdList thread list
# summary (count, stored, old thread in list, helper in list, both thread ids) and the
# helper's own refer-status.
MODULE_START_CASES = (
    "ms-self", "ms-mem-pre", "ms-helper-create", "ms-mem-created",
    "ms-refer-after", "ms-mem-after", "ms-idlist", "ms-helper-self",
)
MODULE_START_OUT_COUNTS = {
    "ms-self": 27, "ms-mem-pre": 2, "ms-helper-create": 3, "ms-mem-created": 2,
    "ms-refer-after": 27, "ms-mem-after": 2, "ms-idlist": 6, "ms-helper-self": 27,
}
_register_campaign_probe(
    "module-start", "PSP-MODULE-START-001", MODULE_START_OUT_COUNTS,
)

VFPU_TRANSCENDENTAL_OPS = (
    "vsin", "vcos", "vexp2", "vlog2", "vrsq", "vrcp", "vsqrt", "vasin",
    "vnrcp", "vnsin", "vrexp2",
)
VFPU_TRANSCENDENTAL_CHUNKS = 8
VFPU_TRANSCENDENTAL_SEMANTIC_CASES = tuple(
    f"{op}-chunk-{chunk:02d}"
    for op in VFPU_TRANSCENDENTAL_OPS
    for chunk in range(VFPU_TRANSCENDENTAL_CHUNKS)
)
_register_campaign_probe(
    "vfpu-transcendental-corpus", "PSP-VFPU-TRANSCENDENTAL-001",
    {
        case_id: (7 if case_id.endswith("-chunk-07") else 8)
        for case_id in VFPU_TRANSCENDENTAL_SEMANTIC_CASES
    },
)

# ge-timing (probe.c, run_ge_timing; #1296): gt-setup, then one pass of the timing and
# completion cells at 222/111 MHz (case tag b111) and one at 333/166 MHz (b166), then the
# GE teardown and gt-done. Timing cells carry 16 words, c13 peeks 17, the other completion
# cells 7, the teardown 5. A timing cell is named for its size parameter, a completion cell
# for its rep. Shape and order only: the stream measures time, so no word is asserted.
GE_TIMING_CLOCK_TAGS = ("b111", "b166")
GE_TIMING_VERTEX_CELLS = (
    "t7-list", "t7-strip", "t7-indexed", "t8-pos16", "t8-pos8", "t8-color", "t8-uv",
    "t8-normal", "t8-full", "t9-lights0", "t9-lights1", "t9-lights4", "t10-weights1",
    "t10-weights4", "t10-weights8",
)
GE_TIMING_ROUND2_SIZES = (8, 16, 32, 64, 128, 256)
GE_TIMING_COMPLETION_CELLS = (
    ("c13-peeks", 17), ("c4-signal", 7), ("c5-busyenq", 7), ("c2-drawsync", 7),
    ("c6-listsync", 7),
)


def _ge_timing_pass_cells() -> tuple[tuple[str, int], ...]:
    """(cell suffix, out count) of one clock pass, in probe order (gt_pass)."""
    cells = ["t0-empty-0"]
    cells += [f"t{n}-{name}-{words}" for words in (1024, 4096, 16384)
              for n, name in ((1, "nop"), (2, "state"), (3, "matrix"))]
    cells += [f"t4-clear-{kind}-{strips}" for kind in ("c8888", "cz8888", "c5650", "cz5650")
              for strips in (1, 4, 16)]
    cells += [f"t5-{form}-{size}" for size in (8, 32, 128)
              for form in ("sprite", "sprite-perprim")]
    cells += [f"t6-{form}-{count}" for count in (1024, 4096, 16384)
              for form in ("tri1px", "tri1px-perprim")]
    cells += [f"{cell}-{verts}" for verts in (1536, 6144, 18432)
              for cell in GE_TIMING_VERTEX_CELLS]
    cells += [f"t11-{fmt}-{size}-{filt}-{strips}"
              for fmt in ("5650", "5650s", "8888", "8888s", "t4", "t4s", "t8", "t8s", "dxt1")
              for size in (64, 512) for filt in ("nearest", "linear") for strips in (1, 4, 16)]
    cells += [f"t12-{state}-{strips}"
              for state in ("base", "blend", "alphatest", "depth", "dither", "xfbase", "fog")
              for strips in (1, 4, 16)]
    cells += [f"t13-clut{entries}-{loads}" for entries in (16, 256) for loads in (64, 256, 1024)]
    cells += [f"t14-copy-{src}-{size}" for src in ("ram", "vram") for size in (64, 256, 480)]
    cells += ["t15-twolists-32"]
    cells += [f"s1-sprite-{w}x{h}-{(256 // w) * (256 // h)}"
              for w in GE_TIMING_ROUND2_SIZES for h in GE_TIMING_ROUND2_SIZES]
    cells += [f"s2-triquad-{size}-{2 * (256 // size) ** 2}" for size in GE_TIMING_ROUND2_SIZES]
    cells += [f"s3-tex-{fmt}-{size}-{strips}" for fmt in ("8888", "8888s", "5650", "t8", "dxt1")
              for size in (128, 256) for strips in (1, 4, 16)]
    cells += ["s4-mix-vertex-fill-0"]
    timed = tuple((cell, 16) for cell in cells)
    return timed + tuple((f"{cell}-r{rep}", count) for cell, count in GE_TIMING_COMPLETION_CELLS
                         for rep in range(8))


GE_TIMING_OUT_COUNTS = {
    "gt-setup": 4,
    **{f"gt-{tag}-{cell}": count for tag in GE_TIMING_CLOCK_TAGS
       for cell, count in _ge_timing_pass_cells()},
    "gt-gu-teardown": 5,
    "gt-done": 4,
}
_register_campaign_probe(
    "ge-timing", "PSP-GE-TIMING-001", GE_TIMING_OUT_COUNTS,
)

# llsc-link: three link windows and the sc behaviours they measure (see probe.c,
# run_llsc_link). Six words per cell: loaded, first sc result, A and B after the
# cell, and the model words for A and B. The parser checks shape only.
_register_campaign_probe(
    "llsc-link", "PSP-LLSC-001",
    {"llsc-control": 6, "llsc-second-sc": 6, "llsc-other-address": 6},
)

# fpu-cc: COP1 condition-code facts (see probe.c, run_fpu_cc). One FCR31 writability
# cell, then for each condition code 0..7 a c.eq.s cell (one word) and a bc1t/bc1f cell
# (four words). The condition code 0 cells are controls; the parser checks shape only.
_FPU_CC_CELLS = ("fpu-cc-fcr31-bits",) + tuple(
    f"fpu-cc{n}-{kind}" for n in range(8) for kind in ("ceq", "branch"))
_register_campaign_probe(
    "fpu-cc", "PSP-FPU-CC-001", {cell: (2 if cell == "fpu-cc-fcr31-bits" else 1 if cell.endswith("-ceq") else 4)
     for cell in _FPU_CC_CELLS},
)

# cpu-timing (probe.c, run_cpu_timing): the 65 measured/restore records are
# followed by a stream-completion record whose out0 is the semantic record count.
_CPU_TIMING_NORMAL_BLOCKS = (2048, 8192, 32768)
_CPU_TIMING_NORMAL_OPS = (
    "alu-addu", "alu-shift", "alu-logic", "multu-mflo-pair", "divu-mflo-pair",
    "load-cache-hit", "store-cache-hit", "branch-taken-delay",
    "branch-not-taken-delay", "branch-useful-delay", "fpu-add-s", "fpu-mul-s",
    "fpu-div-s", "vfpu-add-s", "vfpu-mul-s",
)
_CPU_TIMING_SEMANTIC_CASES = (
    "cpu-timing-clock",
    *(f"{op}-{blocks}" for blocks in _CPU_TIMING_NORMAL_BLOCKS for op in _CPU_TIMING_NORMAL_OPS),
    *(f"{op}-{blocks}" for blocks in (32, 128, 256)
      for op in ("load-cache-miss", "store-cache-miss")),
    "syscall-display-setframebuf",
    "cpu-timing-framebuffer",
    "syscall-display-accumulated-hcount",
    "cpu-timing-ge-idle",
    "syscall-ge-drawsync-done",
    "syscall-ge-list-enqueue",
    "syscall-ge-list-update-stall",
    "cpu-timing-gu-teardown",
    "syscall-vblank-start-latency",
    "cpu-timing-sync-setup",
    "syscall-sema-signal-wait",
    "syscall-lwmutex-lock-unlock",
    "cpu-timing-done",
)
_CPU_TIMING_OUT_COUNTS = {case_id: 4 for case_id in _CPU_TIMING_SEMANTIC_CASES}
_CPU_TIMING_OUT_COUNTS.update({
    "cpu-timing-framebuffer": 5,
    "cpu-timing-ge-idle": 2,
    "syscall-ge-list-enqueue": 7,
    "syscall-ge-list-update-stall": 7,
    "cpu-timing-gu-teardown": 5,
    "cpu-timing-sync-setup": 2,
    "cpu-timing-done": 3,
})
_register_campaign_probe(
    "cpu-timing", "PSP-CPU-TIMING-001",
    _CPU_TIMING_OUT_COUNTS,
    terminal_case="cpu-timing-complete",
)


#: Documented GE eDRAM translation widths (pspge.h: 0 = do not set, else these).
HLE_EDRAM_WIDTHS = (512, 1024, 2048, 4096)


HLE_SAVEDATA_GETSIZE_ABSENT_RESULT = 0x80010002


def validate_hle_savedata_getsize_absent(text: str) -> None:
    """Fail closed unless the save stayed absent around every hle-savedata-getsize dialog.

    Every cell of that probe measures a save that does not exist, so a stick that holds
    the probe's save directory, or a dialog that creates it, voids the run. This is the
    precondition of the measurement, not a console semantic: sceIoGetstat's 0x80010002 is
    the only proof the probe has that the directory is absent.
    """

    results = {record.case_id: record for record in parse_output(text).results}
    for case_id in _HLE_SAVEDATA_GETSIZE_ABSENT_CASES:
        if case_id not in results:
            raise ProtocolError(f"PSP-HLE-SAVEDATA-GETSIZE-001: missing record {case_id!r}")
        result = int(dict(results[case_id].values)["result"], 0)
        if result != HLE_SAVEDATA_GETSIZE_ABSENT_RESULT:
            raise ProtocolError(
                f"PSP-HLE-SAVEDATA-GETSIZE-001: {case_id} returned {result:#010x}, so the save "
                "directory was not absent and the run measured nothing"
            )


def validate_hle_edram_restore(text: str) -> None:
    """Fail closed unless the GE translation width was restored to its original value.

    The probe changes GE state only through sceGeEdramSetAddrTranslation and
    restores the width it found. sceGeEdramSetAddrTranslation(w) sets the width to w
    and returns the width it replaced (set-returning-previous, as captured on the
    PSP-3000 on 2026-10-10; that run was not acceptance-eligible, so the behaviour is
    CAPTURED, not MEASURED), so a read by Set(0) is itself a set to 0. The probe
    therefore verifies its restore with Set(initial), which returns the width now set
    and leaves it in place, and its final read is Set(initial) too. When the restore
    cell ran, its out0 and the final read must both equal the initial width. When the
    initial width was not restorable, every width cell must be SKIP and the final
    read, a Set(0), must return the 0 that the initial read left: the probe cannot put
    a non-documented width back, and says so by that 0.
    """

    parsed = parse_output(text)
    results = {record.case_id: record for record in parsed.results}
    try:
        initial = int(dict(results["edram-width-query-initial"].values)["result"], 0)
        final = int(dict(results["edram-width-query-final"].values)["result"], 0)
    except KeyError as exc:
        raise ProtocolError(f"PSP-HLE-GE-EDRAM-001: missing record {exc}") from exc
    width_cases = [f"edram-width-set-{width}" for width in HLE_EDRAM_WIDTHS]
    restorable = initial in HLE_EDRAM_WIDTHS
    if not restorable:
        if any(results[case].status != "SKIP" for case in width_cases + ["edram-width-restore"]):
            raise ProtocolError(
                "PSP-HLE-GE-EDRAM-001: a width cell ran although the original width "
                f"{initial:#x} is not restorable"
            )
        if final != 0:
            raise ProtocolError(
                f"PSP-HLE-GE-EDRAM-001: final read returned {final:#x}, not 0; with no restore "
                "cell the initial Set(0) left 0 and the final Set(0) must report that 0"
            )
        return
    if any(results[case].status == "SKIP" for case in width_cases + ["edram-width-restore"]):
        raise ProtocolError("PSP-HLE-GE-EDRAM-001: a restorable width cell was skipped")
    # The restore record's `result` holds the pre-restore width (the value its
    # Set(initial) returned) and its `out0` the verifying read (the value a second
    # Set(initial) returned), exactly as the probe records them. Both the verify and
    # the final read are Set(initial): under set-returning-previous each returns the
    # width the restore left and keeps it, so both must equal the original width.
    restore = dict(results["edram-width-restore"].values)
    if int(restore["out0"], 0) != initial:
        raise ProtocolError(
            f"PSP-HLE-GE-EDRAM-001: restore left width {int(restore['out0'], 0):#x}, "
            f"not the original {initial:#x}"
        )
    if final != initial:
        raise ProtocolError(
            f"PSP-HLE-GE-EDRAM-001: final read returned {final:#x}, not the restored "
            f"{initial:#x}; sceGeEdramSetAddrTranslation sets the width and returns the width "
            "it replaced (set-returning-previous), so the final Set(initial) must return the "
            "width the restore left"
        )


#: Single-launch HLE cases whose status is machinery-only: a record is PASS when its calls
#: completed and SKIP when the object it needs was not obtained, and never FAIL.
HLE_MACHINERY_STATUS_CASES = frozenset({
    "hle-vtimer-unit", "hle-vtimer-errors", "hle-kernel-pool-bounds", "hle-power-float-v0",
    "hle-null-out-pointers", "hle-audio-src", "hle-timer-order", "hle-savedata-getsize",
    "hle-savedata-nodata",
    "hle-io-trunc", "hle-thread-time-calls", "hle-module-calls", "hle-module-calls-edge",
    "hle-thread-time-calls-sdk6", "hle-module-calls-sdk6", "hle-module-self-live",
    "hle-unload-armed", "hle-rtc-callback",
    # The movie cases: SKIP where a library is not there or a call before did not return.
    "hle-mpeg-lifecycle", "hle-psmf-player", "hle-mpeg-ycbcr", "hle-mpeg-feed",
    "hle-mpeg-csc16", "hle-mpeg-rest",
    # safe-scalar (probe_kernel_semantics.c) follows the same rule: a row is SKIP when a block,
    # a pool or the second thread was not obtained.
    "safe-scalar",
})
VFPU_RAW_WORD_CASES = frozenset({"vfpu-transcendental-corpus"})
#: Cases whose every cell is an unconditional observation: each record is PASS. hle-io-seek,
#: hle-io-seek-edges, hle-nickname-limit and hle-self-stop-unload are in this set too: their SKIP rows only keep the
#: word count when a precondition is missing (the ms0: directory already exists, the registry
#: does not open) and their FAIL rows mean a probe-owned object could not be set up or, for the
#: two io-seek cases' ms cleanup row, that the probe's ms0: directory is still there afterwards; a
#: stream with either is not a measurement of the cells it names.
HLE_OBSERVATION_CASES = frozenset({"hle-issues-batch", "vfpu-forms", "intr-cause", "vfpu-forms2",
                                   *(case for _, case, _ in PENDING_HLE),
                                   "vfpu-funnel", "vfpu-sort", "vfpu-unmodeled", "vfpu-quad-wb", "vfpu-convert", "vfpu-cc-cmov", "vfpu-vus2i", "vfpu-basic-arith",
                                   "hle-io-seek", "hle-io-seek-edges", "hle-nickname-limit", "hle-self-stop-unload",
                                   "hle-io-open-cells", "hle-io-names", "cpu-edges", "hle-intr-order", "cpu-costs",
                                   "thread-costs", "scratch-costs", "wait-kinds", "cpu-loops", "io-times",
                                   "hle-font-calls", "rtc-zero",
                                   "hle-module-nostart", "vfpu-wide-dot-matrix",
                                   "vfpu-mfv-mtv", "vfpu-constants", "vfpu-round-sep",
                                   "vfpu-prefix-state",
                                   "vfpu-wider-ops",
                                   "vfpu-reserved-widths",
                                   "vfpu-prefix-forms", "vfpu-prefix-widths", "vfpu-prefix-rest", "vfpu-overlap"})

#: hle-kernel-pool-bounds fixed-pool (create, delete) cell pairs.
HLE_POOL_BOUNDS_FPL_PAIRS = (
    ("fpl-create-size-0x00", "fpl-delete-size-0x00"),
    ("fpl-create-size-0x7fffffff", "fpl-delete-size-0x7fffffff"),
)


def validate_hle_pool_bounds_deletes(sequence: SequenceReport) -> None:
    """Fail closed unless each fixed-pool delete cell agrees with its own create cell.

    A refused create is what these creates measure, so the delete cell after it is PASS,
    not SKIP: its out0 is 1 when it issued a delete (the create's out0 says a pool was
    created) and 0 when there was no pool, in which case it made no call and its result
    is 0. This checks the probe's own bookkeeping, like validate_hle_edram_restore; it
    compares no value with a PSP expectation. A pair with a record still missing from a
    partial stream is not checked.
    """

    results = sequence.results
    test_id = sequence.spec.test_id
    for create_id, delete_id in HLE_POOL_BOUNDS_FPL_PAIRS:
        if create_id not in results or delete_id not in results:
            continue
        delete = results[delete_id]
        if delete.status != "PASS":
            raise ProtocolError(
                f"{test_id}: {delete_id} status {delete.status!r}; a fixed-pool delete cell is "
                "PASS whether or not its create returned a pool"
            )
        created = int(dict(results[create_id].values)["out0"], 0)
        values = dict(delete.values)
        issued = int(values["out0"], 0)
        if issued not in (0, 1) or issued != created:
            raise ProtocolError(
                f"{test_id}: {delete_id} out0 {issued:#x} must equal {create_id} out0 "
                f"{created:#x} (1 when a pool was created and deleted, 0 when there was none)"
            )
        if issued == 0 and int(values["result"], 0) != 0:
            raise ProtocolError(
                f"{test_id}: {delete_id} recorded no pool (out0 0) but a non-zero result; "
                "with no pool the cell makes no call"
            )


# ge-exact-* (270 to 274, probe_ge_sample.c, PSP-GE-EXACT-001 to -005): one 20-word record per
# compared cell, in order; a cell whose picture differs from the rule src/rt/ge.c uses may add its
# differences (`<cell>-bad`, three words each) and up to three channel grids (`<cell>-r0`..`-r15`, `-g*`,
# `-b*`, 64 words). A raw cell is one 8-word record and its pixels, 64 a record. So the stream's length
# depends on the measurement; every cell and the order are fixed.
GE_EXACT_FORMATS = ("565", "5551", "4444", "8888")
GE_EXACT_COMPARED: dict[str, tuple[str, ...]] = {
    "ge-exact-blend": (
        *(f"{side}-f{n}" for side in "sd" for n in range(16)), "s-fix", "d-fix", *(f"eq-{n}" for n in range(8)),
        *(f"mix-{mode}-{a}" for mode in ("023", "123", "223", "067", "045") for a in (1, 64, 127, 128, 254))),
    "ge-exact-texfunc": (
        *(f"tf-{n}{tcc}{two}" for two in ("", "x2") for tcc in ("", "a") for n in range(8)),
        *(f"ta-{n}{tcc}" for n in range(5) for tcc in ("", "a")), "ta-0ax2", "ta-2ax2",
        *(f"{kind}-{n}{two}" for kind in ("dec", "env") for n in range(4) for two in ("", "x2")),
        "tx-0", "tx-1", "tx-2", "tx-1a", "tx-2a", "vc-0", "vc-1", "vc-2"),
    "ge-exact-filter": (
        *(f"lin-w{n}" for n in range(16)), *(f"quad-{fmt}-{n}" for fmt in (3, 2, 1, 0) for n in (0, 1))),
    "ge-exact-target": (
        *(f"conv-{fmt}" for fmt in GE_EXACT_FORMATS),
        *(f"dith-{fmt}-{n}" for n in (1, 2, 3) for fmt in GE_EXACT_FORMATS),
        *(f"dbl-{fmt}-{n}" for n in (1, 2) for fmt in GE_EXACT_FORMATS[:3]),
        *(f"t{fmt}-{mode}" for fmt in GE_EXACT_FORMATS[:3] for mode in (
            "023-0", "023-1", "023-64", "023-127", "023-128", "023-254", "123-128", "223-128", "323-128",
            "423-128", "523-128", "045-128", "089-128", "001-128", "01010-128"))),
    "ge-exact-raster": tuple(f"fog-{n}" for n in range(4)),
}
GE_EXACT_RAW: dict[str, tuple[tuple[str, int], ...]] = {
    "ge-exact-filter": tuple(
        (f"{kind}{wrap}-{n}", 16) for kind in ("sweep", "edge") for wrap in ("", "-rep") for n in range(6)),
    "ge-exact-raster": (*((f"fogs-{n}", 4) for n in range(4)), ("gour-span", 56), ("gour-tri0", 64),
                        ("gour-tri1", 64), ("gourw", 4), ("persp0", 64), ("persp1", 64)),
}


# ge-exact-prims (290, the same file, PSP-GE-EXACT-008): raw cells only, so its stream has one shape. Each head has the
# draws made, the guard words written and the list's words (clear mode: the depth values changed) as its last three.
GE_EXACT_PRIMS: dict[str, tuple[tuple[str, int], ...]] = {
    # A strip of two quads: before the state change, after it, and with the change between PRIM and PRIM type 7.
    **{f"nx-{change}": (("", 3),) for change in (
        "none", "lit-amb", "lit-dif", "lit-dir", "lit-one", "lit-off", "lit-on", "mat-amb", "mat-emi", "mat-dif", "mat-src",
        "fog-end", "fog-slope", "fog-col", "fog-on", "fog-off", "tex-size", "tex-small", "tex-shift", "tex-scale",
        "tex-map", "tex-mtx", "tex-addr", "tex-on", "tex-off", "to-flat", "to-smooth", "lit-flat")},
    # Mirrored 2D pictures and their controls, by scale: 20 on 30, 4 on 6, 8 on 12, 16 on 12, 12 on 14, 8 on 4.
    **{f"{kind}{scale}": (("", 8),) for kind in (
        "mir-u", "fwd-u", "swp-u", "tmir-u", "tfwd-u", "mir-v", "fwd-v", "tmir-v") for scale in range(6)},
    **{f"{kind}{scale}": (("", 8),) for kind in ("xmir-u", "xfwd-u", "xtmir-u", "xmir-v") for scale in (0, 3)},
    **{f"turn-{scale}": (("", 8),) for scale in range(5)},
    # Lines, two windows of 16x16 pixels a record.
    "ln-thru-a": (("", 24),), "ln-thru-b": (("", 16),), "ln-xf-a": (("", 24),), "ln-xf-b": (("", 16),),
    # Clear mode: colour (-c) and depth (-z) of 20 states.
    **{f"cl-{kind}": (("-c", 40), ("-z", 20)) for kind in ("line", "point", "spr", "tri")},
}
_register_campaign_probe(
    "ge-exact-prims", "PSP-GE-EXACT-008",
    {**{name: count for cell, records in GE_EXACT_PRIMS.items()
        for name, count in ((cell, 8), *((f"{cell}{part}-{n}", 64) for part, rows in records for n in range(rows)))},
     "vram-restore": 2},
)


# ge-depth-views (294, the same file, PSP-GE-DEPTHMAP-001): each cell numbers the pixels or texels of 16 KiB of VRAM and
# records where the numbers lie: 25 words, then the places of 128 of them.
GE_DEPTH_VIEW_CELLS: tuple[str, ...] = (
    "cpu-v2", "cpu-v4", "cpu-v6",
    "dz-565", "dz-5551", "dz-4444", "dz-8888", "dz-565-w256", "dz-8888-w256", "dz-8888-b13",
    *(f"tx-{texel}{order}-v{view}" for texel in ("565", "8888") for order in ("", "-s") for view in (0, 2, 4, 6)),
    "dz-565-v2", "dz-8888-v2", "dz-8888-v6", "fb-8888-v2", "fb-565-v2", "fb-8888-v6", "fb-565-v6",
)
_register_campaign_probe(
    "ge-depth-views", "PSP-GE-DEPTHMAP-001",
    {"vram": 2, **{name: count for cell in GE_DEPTH_VIEW_CELLS for name, count in ((cell, 25), (f"{cell}-at", 64))},
     "vram-restore": 2},
)


# ge-region (304, the same file, PSP-GE-REGION-001): each cell numbers 64x48 pixels and records where they land with a
# drawing region that does not start at 0: 31 words and a map in six records. A cell that writes depth, z* and c*, has
# 22 words and a map for that too.
GE_REGION_CELLS: tuple[str, ...] = (
    "8888-512-0-0", "565-512-0-0", "8888-128-0-4", "8888-128-8-0", "8888-128-17-3", "8888-128-18-0",
    "8888-128-19-9", "8888-256-0-4", "8888-256-8-0", "8888-256-17-3", "8888-256-18-0", "8888-256-19-9",
    "8888-512-0-4", "8888-512-8-0", "8888-512-17-3", "8888-512-18-0", "8888-512-19-9", "8888-64-18-3",
    "8888-64-19-9", "8888-128-66-16", "8888-512-70-20", "8888-512-131-33", "8888-512-1-17", "8888-192-19-9",
    "8888-480-18-3", "565-64-8-4", "565-64-18-0", "565-64-19-9", "565-128-8-4", "565-128-18-0", "565-128-19-9",
    "565-256-8-4", "565-256-18-0", "565-256-19-9", "565-512-8-4", "565-512-18-0", "565-512-19-9", "565-480-17-5",
    "5551-64-18-3", "5551-512-19-9", "4444-64-18-3", "4444-512-19-9", "tri-8888-64-18-3", "tri-8888-512-19-9",
    "dot-8888-512-19-9", "add-8888-64-18-3", "add-8888-512-19-9", "z512-8888-512-0-0", "z512-565-512-0-0",
    "z512-8888-512-19-9", "z512-565-512-19-9", "z512-8888-256-18-3", "z256-565-256-8-4", "z64-8888-64-18-3",
    "c64-8888-64-18-3", "c512-8888-512-19-9", "t64-8888-64-18-3", "t512-8888-512-19-9",
)
_register_campaign_probe(
    "ge-region", "PSP-GE-REGION-001",
    {name: count for cell in GE_REGION_CELLS for part in (("", "z") if cell[0] in "cz" else ("",))
     for name, count in (((f"{cell}-z", 22) if part else (cell, 31)), *((f"{cell}-{part or 'm'}{i}", 64) for i in range(6)))},
)


# ge-tall (311). Each draw reports the six list words, then checksums, row maps or samples.
GE_TALL_LIMITS = ((271, 271), (272, 272), (300, 300), (479, 479), (511, 511), (1023, 1023), (479, 271), (271, 479))
_register_campaign_probe(
    "ge-tall", "PSP-GE-TALL-001",
    tuple(row for layout in ("565-480", "565-512", "8888-480", "8888-512") for row in (
        *((f"{layout}-{kind}-{r}-{s}", 26) for kind in ("sprite", "tri", "line", "points") for r, s in GE_TALL_LIMITS),
        (f"{layout}-clear", 57),
        *([("shrink", 39)] if layout == "8888-512" else []),
        (f"{layout}-gequal", 50),
    )) + (("vram-restore", 2),),
)


# The launches: a case's own, or ge-exact-rest's (1272), which runs three of them in a row.
GE_EXACT_PARTS: dict[str, tuple[str, ...]] = {
    **{case: (case,) for case in GE_EXACT_COMPARED},
    "ge-exact-rest": ("ge-exact-target", "ge-exact-filter", "ge-exact-raster"),
}


# ge-exact-steps (289, the same file, PSP-GE-EXACT-007): raw cells only, so its stream has one shape.
GE_EXACT_STEPS: tuple[tuple[str, int], ...] = (
    *((cell, 64) for cell in (
        "pw-16", "pw-64", "pw-1000", "pw-floor", "pw-near", "pu-neg", "pu-8", "pu-100", "pu-narrow",
        "pa-1", "pa-3", "pa-thru", "pa-thru-neg", "gt-0", "gt-1", "gt-2")),
    ("gl-left", 24), ("gl-down", 64), ("pc", 64),
)
_register_campaign_probe(
    "ge-exact-steps", "PSP-GE-EXACT-007",
    {name: count for cell, records in GE_EXACT_STEPS
     for name, count in ((cell, 8), *((f"{cell}-{n}", 64) for n in range(records)))},
)


def parse_ge_exact_output(text: str, *, require_complete: bool = True) -> SequenceReport:
    """Parse one ge-exact-* stream: every cell in order, with the difference records it carries."""

    results = parse_output(text).results
    tests = {f"PSP-GE-EXACT-00{n}": case for n, case in enumerate(GE_EXACT_PARTS, 1)}
    campaign_case = tests.get(results[0].test_id if results else "")
    if campaign_case is None:
        raise ProtocolError("not a ge-exact stream")
    present = {record.case_id: len([key for key, _value in record.values if key != "result"]) for record in results}
    counts: dict[str, int] = {}
    for part in GE_EXACT_PARTS[campaign_case]:
        for cell in GE_EXACT_COMPARED[part]:
            counts[cell] = 20
            bad = present.get(f"{cell}-bad")
            if bad is not None:
                if bad == 0 or bad % 3 or bad > 72:
                    raise ProtocolError(f"{cell}-bad carries {bad} words, not up to 24 differences of three")
                counts[f"{cell}-bad"] = bad
            for channel in "rgb":
                if f"{cell}-{channel}0" in present:
                    counts.update({f"{cell}-{channel}{n}": 64 for n in range(16)})
        for cell, records in GE_EXACT_RAW.get(part, ()):
            counts[cell] = 8
            counts.update({f"{cell}-{n}": 64 for n in range(records)})
    spec = StreamSpec(results[0].test_id, tuple(counts), f"{campaign_case}-done")
    counts[spec.terminal_case] = 1
    sequence = parse_sequence(text, spec, require_complete=require_complete)
    _validate_scalar_shape(sequence, counts)
    return sequence


# Every probe of CAMPAIGN_PROBE_CASES writes its result and out words with 0x%08x. A shorter word lost
# digits on its way here and would read as another, smaller number (#6273). protocol._HEX_RE stays
# wider: other probes write fields of their own in other widths.
_CAMPAIGN_WORD_HEX_RE = re.compile(r"^0x[0-9a-fA-F]{8}$")


def parse_campaign_probe_output(
    text: str, campaign_case: str, *, require_complete: bool = True
) -> SequenceReport:
    """Parse one fixed-size campaign stream without asserting PSP outcomes."""

    try:
        spec, counts = CAMPAIGN_PROBE_CASES[campaign_case]
    except KeyError as exc:
        raise ProtocolError(f"unknown campaign probe {campaign_case!r}") from exc
    sequence = parse_sequence(text, spec, require_complete=require_complete)
    _validate_scalar_shape(sequence, counts)
    for record in sequence.results.values():
        for name, value in record.values:
            if (name == "result" or name.startswith("out")) and not _CAMPAIGN_WORD_HEX_RE.fullmatch(value):
                raise ProtocolError(
                    f"{spec.test_id}: {record.case_id} {name}={value!r} must have 8 hex digits"
                )
    if campaign_case == GE_SOLID_TRIANGLE_CASE and require_complete:
        ge_solid_triangle_readback(sequence)
    if campaign_case == "rtc-zero" and sequence.terminal_present:
        if int(dict(sequence.results[spec.terminal_case].values)["result"], 16) != 0:
            raise ProtocolError(f"{spec.test_id}: {spec.terminal_case} must have result zero")
    if campaign_case in HLE_MACHINERY_STATUS_CASES:
        for record in sequence.results.values():
            if record.status not in ("PASS", "SKIP"):
                raise ProtocolError(
                    f"{spec.test_id}: {record.case_id} status {record.status!r} is not "
                    "machinery-only (a cell is PASS or SKIP, never FAIL)"
                )
    if campaign_case == "hle-kernel-pool-bounds":
        validate_hle_pool_bounds_deletes(sequence)
    if campaign_case in VFPU_RAW_WORD_CASES:
        for record in sequence.results.values():
            if record.status != "PASS":
                raise ProtocolError(
                    f"{spec.test_id}: {record.case_id} must carry a produced raw-word record"
                )
    if campaign_case in HLE_OBSERVATION_CASES:
        for record in sequence.results.values():
            if record.status != "PASS":
                raise ProtocolError(
                    f"{spec.test_id}: {record.case_id} status {record.status!r}; every cell "
                    "of this case is an unconditional observation recorded PASS"
                )
    return sequence


# ---------------------------------------------------------------------------
# PSP-HLE-INTR-001 (hle-intr-cells, probe_hle_issues.c): #325 delivery cells
# ---------------------------------------------------------------------------

HLE_INTR_TEST_ID = "PSP-HLE-INTR-001"
HLE_INTR_TERMINAL = "hle-intr-cells-done"
#: The handler-return series, in emission order. Each is `<name>-call<i>` per stored
#: handler call (at most HLE_INTR_TCALLS), then `<name>`, then `<name>-after-zero`; a VTimer
#: series whose create failed is the single FAIL record `<name>` with no out words.
HLE_INTR_SERIES = ("vtimer-ret-20ms", "vtimer-ret-1us", "vtimer-ret-mixed",
                   "alarm-ret-20ms", "alarm-ret-1us")
HLE_INTR_TCALLS = 8
#: The VBLANK cells that run only when a sub-interrupt slot was registered and enabled.
HLE_INTR_VBL_CELLS = ("vbl-free", "vbl-masked-20ms", "vbl-masked-50ms",
                      "vbl-masked-20ms-again", "vbl-hold-25ms")
HLE_INTR_OUT_COUNTS = {
    "vbl-register": 17, "vbl-free": 12, "vbl-masked-20ms": 14, "vbl-masked-50ms": 14,
    "vbl-masked-20ms-again": 14, "vbl-hold-25ms": 16, "vbl-release": 2,
    HLE_INTR_TERMINAL: 1,
}
HLE_INTR_NO_SLOT = 0xFFFFFFFF


def _hle_intr_expected_cases(ids: list[str], results: dict[str, TestResult]) -> list[str]:
    """The record sequence the probe emits, with its run-dependent parts read from the stream.

    How many handler calls each series stored, whether a VTimer was created and whether a
    VBLANK slot was registered and enabled are run facts; everything else is fixed. For a
    stream cut short the rest of the success path is assumed, so parse_sequence sees an
    ordered prefix of it.
    """
    expected: list[str] = []
    for name in HLE_INTR_SERIES:
        calls = 0
        while (calls < HLE_INTR_TCALLS and len(expected) < len(ids)
               and ids[len(expected)] == f"{name}-call{calls}"):
            expected.append(f"{name}-call{calls}")
            calls += 1
        expected.append(name)
        record = results.get(name)
        if not (record is not None and record.status == "FAIL" and calls == 0
                and name.startswith("vtimer-")):
            expected.append(f"{name}-after-zero")
    expected.append("vbl-register")
    register = results.get("vbl-register")
    if register is None or register.status == "PASS":
        expected.extend(HLE_INTR_VBL_CELLS)
        expected.append("vbl-release")
    elif register.status == "FAIL":
        raw_result = dict(register.values).get("result")
        if raw_result is None:
            raise ProtocolError(
                f"{HLE_INTR_TEST_ID}: vbl-register FAIL has no result"
            )
        try:
            slot = int(raw_result, 0)
        except ValueError as exc:
            raise ProtocolError(
                f"{HLE_INTR_TEST_ID}: vbl-register FAIL result is not an integer"
            ) from exc
        if slot != HLE_INTR_NO_SLOT:
            expected.append("vbl-release")
    elif register.status != "PASS":
        raise ProtocolError(
            f"{HLE_INTR_TEST_ID}: vbl-register status {register.status!r} is not PASS or FAIL"
        )
    return expected


def _hle_intr_out_count(case_id: str, record: TestResult) -> int:
    if case_id in HLE_INTR_OUT_COUNTS:
        return HLE_INTR_OUT_COUNTS[case_id]
    if case_id in HLE_INTR_SERIES:
        return 0 if record.status == "FAIL" else 3
    if case_id.endswith("-after-zero"):
        return 1
    return 4  # <series>-call<i>


def parse_hle_intr_cells_output(text: str, *, require_complete: bool = True) -> SequenceReport:
    """Parse the hle-intr-cells stream: exact order, field counts and the probe's bookkeeping.

    The checks compare the probe with itself: call rows carry sequence numbers 1..n, a series
    has as many call rows as its count says (up to the eight the probe stores), the VBLANK
    cells are present exactly when a slot was registered and enabled, and the release is
    present whenever a slot was registered. No returned value is compared with an expected
    PSP value.
    """

    parsed = parse_output(text)
    ids = [record.case_id for record in parsed.results]
    by_id = {record.case_id: record for record in parsed.results}
    spec = StreamSpec(HLE_INTR_TEST_ID, tuple(_hle_intr_expected_cases(ids, by_id)),
                      HLE_INTR_TERMINAL)
    sequence = parse_sequence(text, spec, require_complete=require_complete)
    _validate_scalar_shape(sequence, {case_id: _hle_intr_out_count(case_id, record)
                                      for case_id, record in sequence.results.items()})
    results = sequence.results
    for case_id, record in results.items():
        values = {key: int(value, 0) for key, value in record.values}
        if case_id in HLE_INTR_SERIES:
            if record.status == "FAIL":
                if not case_id.startswith("vtimer-"):
                    raise ProtocolError(f"{HLE_INTR_TEST_ID}: {case_id} FAIL; only a VTimer "
                                        "create can fail a series")
                continue
            if record.status != "PASS":
                raise ProtocolError(f"{HLE_INTR_TEST_ID}: {case_id} status {record.status!r} "
                                    "is not PASS")
            calls = sum(1 for other in results if other.startswith(f"{case_id}-call"))
            if calls != min(values["out0"], HLE_INTR_TCALLS):
                raise ProtocolError(
                    f"{HLE_INTR_TEST_ID}: {case_id} counts {values['out0']:#x} calls but "
                    f"{calls} call rows were recorded (the probe stores at most "
                    f"{HLE_INTR_TCALLS})")
        elif case_id == "vbl-register":
            slot, enable = values["result"], values["out0"]
            registered = slot != HLE_INTR_NO_SLOT
            if registered and slot >= 16:
                raise ProtocolError(
                    f"{HLE_INTR_TEST_ID}: vbl-register slot {slot:#x} is not 0..15")
            enabled = registered and enable < 0x80000000
            if record.status != ("PASS" if enabled else "FAIL"):
                raise ProtocolError(
                    f"{HLE_INTR_TEST_ID}: vbl-register status {record.status!r} disagrees "
                    f"with slot {slot:#x} and enable {enable:#x}")
        elif case_id != HLE_INTR_TERMINAL:
            if record.status != "PASS":
                raise ProtocolError(f"{HLE_INTR_TEST_ID}: {case_id} status {record.status!r} "
                                    "is not PASS")
            call = re.fullmatch(r"(.+)-call(\d+)", case_id)
            if call is not None and values["result"] != int(call.group(2)) + 1:
                raise ProtocolError(
                    f"{HLE_INTR_TEST_ID}: {case_id} sequence {values['result']:#x} is not "
                    f"{int(call.group(2)) + 1}")
    return sequence


REGISTRY_MODELED_KEYS = frozenset({
    "language", "button_assign", "date_format", "time_format", "timezone",
    "summer_time", "adhoc_channel",
})
REGISTRY_TEST_ID = "PSP-REGISTRY-001"


@dataclass(frozen=True)
class RegistryReadOnlyReport:
    parsed: object
    complete: bool
    categories: tuple[str, ...]
    keys: tuple[str, ...]


def parse_registry_readonly_output(
    text: str, *, require_complete: bool = True
) -> RegistryReadOnlyReport:
    """Validate the ordered, dynamically sized, read-only registry census."""

    parsed = parse_output(text)
    records = [record for record in parsed.results if record.test_id == REGISTRY_TEST_ID]
    if len(records) != len(parsed.results):
        raise ProtocolError(f"{REGISTRY_TEST_ID}: foreign test_id in registry stream")
    if not records:
        raise ProtocolError(f"{REGISTRY_TEST_ID}: registry stream has no records")

    expected_fixed = ("registry-open", "registry-errors")
    if tuple(record.case_id for record in records[:min(len(records), 2)]) != \
            expected_fixed[:min(len(records), 2)]:
        raise ProtocolError(f"{REGISTRY_TEST_ID}: stream must start with {list(expected_fixed)}")
    if len(records) > 0:
        _validate_registry_fields(records[0], {"result", "out0", "out1"})
    if len(records) > 1:
        _validate_registry_fields(
            records[1], {
                "result", "out0", "out1", "out2", "out3", "out4", "out5", "out6"
            }
        )

    categories: list[str] = []
    keys: list[str] = []
    terminal = records[-1].case_id == "registry-done"
    body = records[2: -1 if terminal else None]
    for index, record in enumerate(body):
        raw_fields = dict(record.values)
        if record.case_id == "registry-bad-handle":
            # The forged-handle call runs last so a fault there cannot hide
            # the census; nothing but registry-done may follow it.
            if index != len(body) - 1:
                raise ProtocolError(
                    f"{REGISTRY_TEST_ID}: registry-bad-handle must follow the census"
                )
            _validate_registry_fields(record, {"result", "out0", "out1"})
        elif record.case_id.startswith("registry-category-"):
            values = _io_fields(
                REGISTRY_TEST_ID, record, {"result", "out0", "out1", "detail"}, {"detail"}
            )
            detail = str(values["detail"])
            _validate_registry_name(detail, category=True)
            categories.append(detail)
        elif record.case_id.startswith("registry-key-"):
            common = {"result", "out0", "out1", "out2", "out3", "detail"}
            expected_fields = common | ({"value_hex"} if "value_hex" in raw_fields else set())
            values = _io_fields(
                REGISTRY_TEST_ID, record, expected_fields, {"detail", "value_hex"}
            )
            detail = str(values["detail"])
            _validate_registry_name(detail, category=False)
            name = detail.rsplit("/", 1)[-1]
            has_value = values["out2"] == 1
            if name in REGISTRY_MODELED_KEYS:
                if has_value != ("value_hex" in values):
                    raise ProtocolError(
                        f"{REGISTRY_TEST_ID}: modeled key value presence disagrees for {name}"
                    )
            elif "value_hex" in values or has_value:
                raise ProtocolError(
                    f"{REGISTRY_TEST_ID}: non-modeled key value must not be recorded"
                )
            if "value_hex" in values and not re.fullmatch(
                r"(?:[0-9a-fA-F]{2})*", str(values["value_hex"])
            ):
                raise ProtocolError(f"{REGISTRY_TEST_ID}: value_hex is not byte encoded")
            keys.append(detail)
        else:
            raise ProtocolError(f"{REGISTRY_TEST_ID}: unexpected record {record.case_id!r}")

    if terminal:
        if len(records) < 2 or records[-2].case_id != "registry-bad-handle":
            raise ProtocolError(
                f"{REGISTRY_TEST_ID}: registry-bad-handle must precede registry-done"
            )
        done = records[-1]
        done_values = _io_fields(
            REGISTRY_TEST_ID, done, {"result", "out0", "out1", "out2"}, set()
        )
        if done_values["out0"] != len(categories) or done_values["out1"] != len(keys) or \
                done_values["out2"] != len(records) - 1:
            raise ProtocolError(f"{REGISTRY_TEST_ID}: registry completion counts disagree")
    elif require_complete:
        raise ProtocolError(f"{REGISTRY_TEST_ID}: registry stream is missing registry-done")

    ordered = [record.case_id for record in records]
    if terminal and ordered[-1] != "registry-done":
        raise ProtocolError(f"{REGISTRY_TEST_ID}: registry-done must be last")
    if len(set(ordered)) != len(ordered):
        raise ProtocolError(f"{REGISTRY_TEST_ID}: duplicate record case_id")
    return RegistryReadOnlyReport(
        parsed=parsed,
        complete=terminal,
        categories=tuple(categories),
        keys=tuple(keys),
    )


def _validate_registry_fields(record, expected: set[str]) -> None:
    _io_fields(REGISTRY_TEST_ID, record, expected, {"detail"})


def _validate_registry_name(value: str, *, category: bool) -> None:
    parts = value.split("/")
    if not value or value.startswith("/") or ".." in parts or any(
        not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", part) for part in parts
    ):
        raise ProtocolError(f"{REGISTRY_TEST_ID}: unsafe registry name {value!r}")
    if category and value != "CONFIG" and not value.startswith("CONFIG/"):
        raise ProtocolError(f"{REGISTRY_TEST_ID}: category is outside /CONFIG: {value!r}")


# ---------------------------------------------------------------------------
# PSP-REGISTRY-002 read-only font-registry walk (tests/fixtures/psp_oracle/registry_walk.h)
#
# The stream is font-registry-open, then font-category/font-key records in the
# walk's enumeration order, then font-registry-done. The parser re-checks the
# walk's safety contract on the evidence itself: a category appears only right
# after the key record that listed it as an on-route directory with a name
# that round-trips, the root is never opened (it is listed through the registry
# handle, and its children are opened only when that listing showed /CONFIG as
# a directory), values appear only inside /DATA/FONT and
# /SYSPROFILE/RESOLUTION, and every listed key is accounted for in order. It
# does not decide PSP values.
# ---------------------------------------------------------------------------

REGISTRY_FONT_TEST_ID = "PSP-REGISTRY-002"
REGISTRY_FONT_ROUTES = (("DATA", "FONT"), ("SYSPROFILE", "RESOLUTION"))
REGISTRY_FONT_NAME_MAX = 26
REGISTRY_FONT_KEYS_MAX = 64
REGISTRY_FONT_DEPTH_MAX = 6
REGISTRY_FONT_VALUE_MAX = 1024
REGISTRY_FONT_ERROR = 0xFFFFFFFF
REGISTRY_FONT_TYPE_DIR = 1
REGISTRY_FONT_KEY_METADATA = 0
REGISTRY_FONT_KEY_VALUE = 1
REGISTRY_FONT_KEY_OPENED = 2
REGISTRY_FONT_KEY_OFF_ROUTE = 3
REGISTRY_FONT_KEY_NAME_REFUSED = 4
REGISTRY_FONT_KEY_DEPTH_LIMIT = 5
REGISTRY_FONT_KEY_OPEN_LIMIT = 6
REGISTRY_FONT_KEY_VALUE_SIZE = 7
REGISTRY_FONT_KEY_INFO_FAILED = 8
REGISTRY_FONT_KEY_NAME_UNSAFE = 9
REGISTRY_FONT_KEY_ROOT_UNVERIFIED = 10
REGISTRY_FONT_ROOT_ANCHOR = "/CONFIG"
_REGISTRY_FONT_REFUSALS = frozenset({
    REGISTRY_FONT_KEY_NAME_REFUSED, REGISTRY_FONT_KEY_DEPTH_LIMIT, REGISTRY_FONT_KEY_OPEN_LIMIT,
    REGISTRY_FONT_KEY_ROOT_UNVERIFIED,
})
_REGISTRY_FONT_NAME_RE = re.compile(r"[A-Za-z0-9_.-]{1,26}")


@dataclass(frozen=True)
class RegistryFontKey:
    path: str
    index: int
    type: int
    size: int
    disposition: int
    value: bytes | None


@dataclass(frozen=True)
class RegistryFontReport:
    parsed: object
    complete: bool
    registry_opened: bool
    root_enumerated: bool
    root_verified: bool
    categories: tuple[str, ...]
    opened: tuple[str, ...]
    keys: tuple[RegistryFontKey, ...]


def _font_components(path: str) -> list[str]:
    if path == "/":
        return []
    if not path.startswith("/") or path.endswith("/"):
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: malformed registry path {path!r}")
    parts = path[1:].split("/")
    if any(not _REGISTRY_FONT_NAME_RE.fullmatch(part) for part in parts):
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: unsafe registry path {path!r}")
    return parts


def _font_on_route(parts: list[str]) -> bool:
    """Whether a directory at ``parts`` may be entered: a route prefix or below a route."""

    span = min(len(parts), 2)
    return bool(parts) and any(tuple(parts[:span]) == route[:span] for route in REGISTRY_FONT_ROUTES)


def _font_value_subtree(parent: list[str]) -> bool:
    """Whether keys of the directory ``parent`` are inside a value subtree."""

    return len(parent) >= 2 and tuple(parent[:2]) in REGISTRY_FONT_ROUTES


def _font_reopenable(name: str) -> bool:
    return 0 < len(name) < REGISTRY_FONT_NAME_MAX and not name.startswith("__NAKAGAWA")


def _font_fields(record: TestResult, expected: set[str]) -> dict[str, int | str]:
    return _io_fields(
        REGISTRY_FONT_TEST_ID,
        record,
        expected,
        {"detail", "value_hex", "name_hex"},
        byte_hex_fields={"value_hex", "name_hex"},
    )


def parse_registry_font_output(
    text: str, *, require_complete: bool = True
) -> RegistryFontReport:
    """Validate the read-only font-registry walk and its safety contract."""

    parsed = parse_output(text)
    records = list(parsed.results)
    if any(record.test_id != REGISTRY_FONT_TEST_ID for record in records):
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: foreign test_id in font-registry stream")
    if records[0].case_id != "font-registry-open":
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: stream must start with font-registry-open")
    opening = _font_fields(records[0], {"result", "out0", "out1"})
    registry_opened = _int_field(opening, "result") == 0
    if (records[0].status == "PASS") != registry_opened:
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: font-registry-open status disagrees")
    terminal = records[-1].case_id == "font-registry-done" and len(records) > 1
    body = records[1:-1] if terminal else records[1:]
    if not registry_opened and body:
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: records after a failed registry open")

    categories: list[str] = []
    opened: list[str] = []
    keys: list[RegistryFontKey] = []
    stack: list[list] = []  # [path, count, next index]
    pending_open: str | None = None
    root_enumerated = False
    for record in body:
        if record.case_id.startswith("font-category-"):
            if record.case_id != f"font-category-{len(categories):04d}":
                raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} is out of sequence")
            values = _font_fields(record, {"result", "out0", "out1", "out2", "out3", "detail"})
            path = str(values["detail"])
            parts = _font_components(path)
            result = _int_field(values, "result")
            out0 = _int_field(values, "out0")
            out1 = _int_field(values, "out1")
            out2 = _int_field(values, "out2")
            out3 = _int_field(values, "out3")
            usable = (result == 0 and out0 == 0
                      and out1 <= REGISTRY_FONT_KEYS_MAX
                      and (out1 == 0 or out2 == 0))
            if (record.status == "PASS") != usable:
                raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} status disagrees")
            if out3 != len(parts):
                raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} depth disagrees")
            if not categories:
                if path != "/" or result != 0:
                    raise ProtocolError(
                        f"{REGISTRY_FONT_TEST_ID}: the first category must be the root listing"
                    )
                root_enumerated = usable
            else:
                # Safety: a category exists in the evidence only because the key record just
                # before it listed it as an on-route directory whose name round-trips.
                if pending_open != path:
                    raise ProtocolError(
                        f"{REGISTRY_FONT_TEST_ID}: {path} was opened without being listed "
                        "as an on-route directory just before"
                    )
                if (not _font_on_route(parts) or len(parts) > REGISTRY_FONT_DEPTH_MAX
                        or not all(_font_reopenable(part) for part in parts)):
                    raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {path} must never be opened")
                if result == 0:
                    opened.append(path)
            pending_open = None
            categories.append(path)
            if usable and out1 > 0:
                stack.append([path, out1, 0])
            continue

        if not record.case_id.startswith("font-key-"):
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: unexpected record {record.case_id!r}")
        if pending_open is not None:
            raise ProtocolError(
                f"{REGISTRY_FONT_TEST_ID}: {pending_open} was listed as opened but has no category"
            )
        if record.case_id != f"font-key-{len(keys):04d}":
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} is out of sequence")
        base = {"result", "out0", "out1", "out2", "out3", "out4", "detail"}
        raw = dict(record.values)
        extra = set(raw) - base
        if extra not in (set(), {"value_hex"}, {"name_hex"}):
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} has invalid fields")
        values = _font_fields(record, base | extra)
        while stack and stack[-1][2] >= stack[-1][1]:
            stack.pop()
        if not stack:
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} has no listing parent")
        parent_path, _count, index = stack[-1]
        if _int_field(values, "out2") != index:
            raise ProtocolError(
                f"{REGISTRY_FONT_TEST_ID}: {record.case_id} breaks the enumeration order"
            )
        stack[-1][2] += 1
        disposition = _int_field(values, "out3")
        path = str(values["detail"])
        if disposition == REGISTRY_FONT_KEY_NAME_UNSAFE:
            # name_hex is the whole listing slot; a usable name is NUL-terminated inside it.
            slot = bytes.fromhex(str(values.get("name_hex", "")))
            name = slot.split(b"\0", 1)[0] if b"\0" in slot else None
            if ("name_hex" not in values or len(slot) != REGISTRY_FONT_NAME_MAX + 1
                    or path != parent_path
                    or _int_field(values, "result") != REGISTRY_FONT_ERROR
                    or record.status != "FAIL"
                    or (name is not None
                        and _REGISTRY_FONT_NAME_RE.fullmatch(name.decode("latin-1")))):
                raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} unsafe-name record")
            keys.append(RegistryFontKey(parent_path, index, REGISTRY_FONT_ERROR,
                                        REGISTRY_FONT_ERROR, disposition, None))
            continue
        if "name_hex" in values:
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} has a stray name_hex")
        parts = _font_components(path)
        parent_parts = _font_components(parent_path)
        if parts[:-1] != parent_parts or not parts:
            raise ProtocolError(
                f"{REGISTRY_FONT_TEST_ID}: {record.case_id} is not a child of {parent_path}"
            )
        out0 = _int_field(values, "out0")
        out1 = _int_field(values, "out1")
        out4 = _int_field(values, "out4")
        is_dir = out0 == REGISTRY_FONT_TYPE_DIR
        in_values = _font_value_subtree(parent_parts)
        value = None
        if "value_hex" in values:
            if disposition != REGISTRY_FONT_KEY_VALUE or out4 != 0 or not in_values:
                raise ProtocolError(
                    f"{REGISTRY_FONT_TEST_ID}: {record.case_id} carries a value it must not have"
                )
            value = bytes.fromhex(str(values["value_hex"]))
            if len(value) != out1:
                raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} value size disagrees")
        ok = _int_field(values, "result") == 0
        if (record.status == "PASS") != ok:
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: {record.case_id} status disagrees")
        if disposition == REGISTRY_FONT_KEY_INFO_FAILED:
            consistent = not ok
        elif not ok:
            consistent = False
        elif disposition == REGISTRY_FONT_KEY_METADATA:
            consistent = not is_dir and not in_values and out4 == REGISTRY_FONT_ERROR
        elif disposition == REGISTRY_FONT_KEY_VALUE:
            consistent = (not is_dir and in_values
                          and 0 < out1 <= REGISTRY_FONT_VALUE_MAX
                          and (out4 == 0) == (value is not None))
        elif disposition == REGISTRY_FONT_KEY_VALUE_SIZE:
            consistent = (not is_dir and in_values and out4 == REGISTRY_FONT_ERROR
                          and not 0 < out1 <= REGISTRY_FONT_VALUE_MAX)
        elif disposition == REGISTRY_FONT_KEY_OPENED:
            consistent = (is_dir and _font_on_route(parts) and _font_reopenable(parts[-1])
                          and len(parts) <= REGISTRY_FONT_DEPTH_MAX)
            pending_open = path
        elif disposition == REGISTRY_FONT_KEY_OFF_ROUTE:
            consistent = is_dir and not _font_on_route(parts)
        elif disposition == REGISTRY_FONT_KEY_NAME_REFUSED:
            consistent = is_dir and _font_on_route(parts) and not _font_reopenable(parts[-1])
        elif disposition in (REGISTRY_FONT_KEY_DEPTH_LIMIT, REGISTRY_FONT_KEY_OPEN_LIMIT):
            consistent = is_dir and _font_on_route(parts)
        elif disposition == REGISTRY_FONT_KEY_ROOT_UNVERIFIED:
            consistent = is_dir and _font_on_route(parts) and len(parts) == 1
        else:
            consistent = False
        if not consistent:
            raise ProtocolError(
                f"{REGISTRY_FONT_TEST_ID}: {record.case_id} disposition {disposition} "
                "disagrees with its key"
            )
        keys.append(RegistryFontKey(path, index, out0, out1,
                                    disposition, value))

    if pending_open is not None:
        raise ProtocolError(
            f"{REGISTRY_FONT_TEST_ID}: {pending_open} was listed as opened but has no category"
        )
    anchor_listed = any(key.path == REGISTRY_FONT_ROOT_ANCHOR
                        and key.type == REGISTRY_FONT_TYPE_DIR for key in keys)
    root_opened = any(key.disposition == REGISTRY_FONT_KEY_OPENED
                      and key.path.count("/") == 1 for key in keys)
    root_refused = any(key.disposition == REGISTRY_FONT_KEY_ROOT_UNVERIFIED for key in keys)
    if root_opened and not anchor_listed:
        raise ProtocolError(
            f"{REGISTRY_FONT_TEST_ID}: a root category was opened although the listing did not "
            f"show {REGISTRY_FONT_ROOT_ANCHOR} as a directory"
        )
    root_verified = False
    if terminal:
        done = _font_fields(records[-1], {
            "result", "out0", "out1", "out2", "out3", "out4", "out5", "out6",
        })
        root_verified = done["out6"] == 1
        if (done["out6"] not in (0, 1)
                or (root_verified and (root_refused or not anchor_listed))
                or (not root_verified and root_opened)):
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: font-registry-done root check disagrees")
        while stack and stack[-1][2] >= stack[-1][1]:
            stack.pop()
        if stack:
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: listed keys are missing before done")
        refused = sum(1 for key in keys if key.disposition in _REGISTRY_FONT_REFUSALS)
        expected = {
            "out0": len(categories), "out1": len(keys), "out2": len(records) - 1,
            "out3": len(opened), "out4": refused, "out5": int(root_enumerated),
        }
        if any(done[field] != value for field, value in expected.items()):
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: font-registry-done counts disagree")
        if not registry_opened and done["result"] != REGISTRY_FONT_ERROR:
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: registry closed without being opened")
        if registry_opened and not categories:
            raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: the root listing record is missing")
    elif require_complete:
        raise ProtocolError(f"{REGISTRY_FONT_TEST_ID}: stream is missing font-registry-done")
    return RegistryFontReport(
        parsed=parsed,
        complete=terminal,
        registry_opened=registry_opened,
        root_enumerated=root_enumerated,
        root_verified=root_verified,
        categories=tuple(categories),
        opened=tuple(opened),
        keys=tuple(keys),
    )


def _s32(value: int) -> int:
    return value - (1 << 32) if value & 0x80000000 else value


# ---------------------------------------------------------------------------
# PSP-FONTFILES-001 read-only copy of flash0:/font (tests/fixtures/psp_oracle/font_files.h)
#
# font-dir-open, then (when the listing opened) font-mkdir, font-entry-NNNN in
# listing order, font-dir-close, one font-copy-NNNN per copy candidate, and
# font-files-done. The parser checks the order, that only regular files with
# safe names inside the size bound were copied, and that a copy passes only
# when its three digests and byte counts agree. The copies and digests are
# private evidence; this parser never decides what a console should hold.
# ---------------------------------------------------------------------------

FONT_FILES_TEST_ID = "PSP-FONTFILES-001"
FONT_FILES_ENTRIES_MAX = 64
FONT_FILES_FILE_MAX = 16 * 1024 * 1024
FONT_FILES_MATCH_ALL = 7
_FONT_FILES_NAME_RE = re.compile(r"[A-Za-z0-9_-][A-Za-z0-9_.-]{0,62}")
_SHA256_TEXT_RE = re.compile(r"[0-9a-f]{64}")


@dataclass(frozen=True)
class FontFileEntry:
    name: str | None
    name_hex: str | None
    mode: int
    attr: int
    size: int
    disposition: int


@dataclass(frozen=True)
class FontFileCopy:
    name: str
    size: int
    sha256: str
    readback_sha256: str
    reread_sha256: str
    match: int
    verified: bool


@dataclass(frozen=True)
class FontFilesReport:
    parsed: object
    complete: bool
    listed: bool
    entries: tuple[FontFileEntry, ...]
    copies: tuple[FontFileCopy, ...]


def _io_fields(
    test_id: str,
    record: TestResult,
    expected: set[str] | frozenset[str],
    text: set[str] | frozenset[str],
    *,
    byte_hex_fields: set[str] | frozenset[str] = frozenset(),
) -> dict[str, int | str]:
    values = dict(record.values)
    if set(values) != expected:
        raise ProtocolError(
            f"{test_id}: {record.case_id} fields must be {sorted(expected)}, got {sorted(values)}"
        )
    out: dict[str, int | str] = {}
    for field, value in values.items():
        if field in text:
            if field in byte_hex_fields and not re.fullmatch(r"(?:[0-9a-f]{2})*", value):
                raise ProtocolError(f"{test_id}: {record.case_id} {field} is not byte encoded")
            out[field] = value
            continue
        try:
            out[field] = int(value, 0)
        except ValueError as exc:
            raise ProtocolError(f"{test_id}: {record.case_id} {field} is not an integer") from exc
    return out


def parse_font_files_output(text: str, *, require_complete: bool = True) -> FontFilesReport:
    """Validate the flash0:/font listing-and-copy stream."""

    tid = FONT_FILES_TEST_ID
    parsed = parse_output(text)
    records = list(parsed.results)
    if any(record.test_id != tid for record in records):
        raise ProtocolError(f"{tid}: foreign test_id in font-files stream")
    if records[0].case_id != "font-dir-open":
        raise ProtocolError(f"{tid}: stream must start with font-dir-open")
    opening = _io_fields(tid, records[0], {"result", "out0", "out1"}, set())
    listed = _s32(_int_field(opening, "result")) >= 0
    if (records[0].status == "PASS") != listed:
        raise ProtocolError(f"{tid}: font-dir-open status disagrees")
    terminal = len(records) > 1 and records[-1].case_id == "font-files-done"
    body = records[1:-1] if terminal else records[1:]
    entries: list[FontFileEntry] = []
    copies: list[FontFileCopy] = []
    candidates: list[FontFileEntry] = []
    closed = False
    if not listed and body:
        raise ProtocolError(f"{tid}: records after a listing that did not open")
    if body:
        if body[0].case_id != "font-mkdir":
            raise ProtocolError(f"{tid}: font-mkdir must follow an opened listing")
        _io_fields(tid, body[0], {"result"}, set())
    for record in body[1:]:
        if record.case_id.startswith("font-entry-"):
            if closed or record.case_id != f"font-entry-{len(entries):04d}":
                raise ProtocolError(f"{tid}: {record.case_id} is out of sequence")
            raw = dict(record.values)
            name_field = {"detail"} if "detail" in raw else {"name_hex"}
            values = _io_fields(tid, record, {"result", "out0", "out1", "out2", "out3", "out4"}
                                | name_field, {"detail", "name_hex"})
            name = values.get("detail")
            name_hex = values.get("name_hex")
            if name is not None and not _FONT_FILES_NAME_RE.fullmatch(str(name)):
                raise ProtocolError(f"{tid}: {record.case_id} prints an unsafe name")
            if name_hex is not None and not re.fullmatch(r"(?:[0-9a-f]{2}){1,64}", str(name_hex)):
                raise ProtocolError(f"{tid}: {record.case_id} name_hex is not byte encoded")
            out0 = _int_field(values, "out0")
            out1 = _int_field(values, "out1")
            out2 = _int_field(values, "out2")
            out3 = _int_field(values, "out3")
            result = _int_field(values, "result")
            disposition = _int_field(values, "out4")
            size = out2 | (out3 << 32)
            if size & (1 << 63):
                size -= 1 << 64
            regular = (out0 & 0xF000) == 0x2000
            consistent = {
                0: regular and name is not None and 0 <= size <= FONT_FILES_FILE_MAX,
                1: not regular,
                2: regular and name is None,
                3: regular and name is not None and not 0 <= size <= FONT_FILES_FILE_MAX,
            }.get(disposition, False)
            if not consistent or result <= 0 or record.status != "PASS":
                raise ProtocolError(f"{tid}: {record.case_id} disposition {disposition} disagrees")
            entry = FontFileEntry(None if name is None else str(name),
                                  None if name_hex is None else str(name_hex),
                                  out0, out1, size, disposition)
            entries.append(entry)
            if disposition == 0:
                candidates.append(entry)
        elif record.case_id == "font-dir-close":
            if closed:
                raise ProtocolError(f"{tid}: font-dir-close repeats")
            values = _io_fields(tid, record, {"result", "out0", "out1"}, set())
            out0 = _int_field(values, "out0")
            out1 = _int_field(values, "out1")
            result = _int_field(values, "result")
            if out0 != len(entries):
                raise ProtocolError(f"{tid}: font-dir-close entry count disagrees")
            if out1 == 0xFFFFFFFF and len(entries) != FONT_FILES_ENTRIES_MAX:
                raise ProtocolError(f"{tid}: font-dir-close end result disagrees")
            if (record.status == "PASS") != (result == 0 and out1 == 0):
                raise ProtocolError(f"{tid}: font-dir-close status disagrees")
            closed = True
        elif record.case_id.startswith("font-copy-"):
            index = len(copies)
            if not closed or record.case_id != f"font-copy-{index:04d}" or index >= len(candidates):
                raise ProtocolError(f"{tid}: {record.case_id} is out of sequence")
            values = _io_fields(
                tid, record,
                {"result", *(f"out{i}" for i in range(9)), "detail", "sha256",
                 "readback_sha256", "reread_sha256"},
                {"detail", "sha256", "readback_sha256", "reread_sha256"},
            )
            entry = candidates[index]
            if values["detail"] != entry.name:
                raise ProtocolError(f"{tid}: {record.case_id} copies a file it did not list")
            digests = [str(values[field]) for field in ("sha256", "readback_sha256", "reread_sha256")]
            if not all(_SHA256_TEXT_RE.fullmatch(digest) for digest in digests):
                raise ProtocolError(f"{tid}: {record.case_id} digests are malformed")
            match = _int_field(values, "out8")
            expected = 0
            out1 = _int_field(values, "out1")
            read_a = _s32(out1)
            if read_a >= 0 and _int_field(values, "out3") == out1 \
                    and _int_field(values, "out5") == out1 \
                    and digests[0] == digests[1]:
                expected |= 1
            if read_a >= 0 and _int_field(values, "out7") == out1 and digests[0] == digests[2]:
                expected |= 2
            if read_a >= 0 and read_a == entry.size:
                expected |= 4
            # A failed write leaves fewer bytes written than read, so the counts decide bit 0 too.
            if match != expected:
                raise ProtocolError(f"{tid}: {record.case_id} match bits disagree with its counts")
            verified = match == FONT_FILES_MATCH_ALL
            if verified != (_int_field(values, "result") == 0) or (record.status == "PASS") != verified:
                raise ProtocolError(f"{tid}: {record.case_id} status disagrees with its checks")
            copies.append(FontFileCopy(entry.name or "", entry.size, digests[0], digests[1],
                                       digests[2], match, verified))
        else:
            raise ProtocolError(f"{tid}: unexpected record {record.case_id!r}")
    if terminal:
        if listed and (not closed or len(copies) != len(candidates)):
            raise ProtocolError(f"{tid}: listing or copies incomplete before font-files-done")
        done = _io_fields(tid, records[-1], {"result", "out0", "out1", "out2", "out3"}, set())
        expected_done = {
            "out0": len(entries), "out1": len(candidates),
            "out2": sum(1 for copy in copies if copy.verified), "out3": len(records) - 1,
        }
        if any(done[field] != value for field, value in expected_done.items()):
            raise ProtocolError(f"{tid}: font-files-done counts disagree")
    elif require_complete:
        raise ProtocolError(f"{tid}: stream is missing font-files-done")
    return FontFilesReport(parsed, terminal, listed, tuple(entries), tuple(copies))


# ---------------------------------------------------------------------------
# PSP-FONTLIST-001 the system font list as the console's own font library reports
# it (tests/fixtures/psp_oracle/font_list.h)
#
# font-list-newlib, then (when the library opened) font-list-count, and when the
# count is positive font-list-list, font-list-entry-NNNN for every requested
# index, font-info-NNNN for the same indices, then font-list-donelib and
# font-list-done. Entries carry the raw style bytes as raw_hex with words 0-7
# and 40-41 as out0-out9. The parser checks the order, the field sets, each
# record's own consistency and the counts; it never decides what fonts a console
# should hold. Names inside the entries are console strings and stay private.
# ---------------------------------------------------------------------------

FONT_LIST_TEST_ID = "PSP-FONTLIST-001"
FONT_LIST_ENTRIES_MAX = 64
FONT_LIST_STYLE_BYTES = 168
FONT_LIST_UNTOUCHED = 0xA5A5A5A5
_FONT_LIST_WORD_FIELDS = frozenset(f"out{i}" for i in range(10))
_FONT_LIST_RAW_RE = re.compile(r"(?:[0-9a-f]{2}){168}")


@dataclass(frozen=True)
class FontListEntry:
    index: int
    words: tuple[int, ...]
    raw: bytes
    ok: bool
    result: int


@dataclass(frozen=True)
class FontListReport:
    parsed: object
    complete: bool
    library: int
    library_ok: bool
    count: int | None
    requested: int
    entries: tuple[FontListEntry, ...]
    infos: tuple[FontListEntry, ...]
    failures: int | None


def _font_list_error_clean(error: int) -> bool:
    """An error word the library wrote as 0, or never wrote (the probe's untouched marker)."""
    return error in (0, FONT_LIST_UNTOUCHED)


def _font_list_entry(tid: str, record, prefix: str, index: int) -> FontListEntry:
    expected_id = f"{prefix}{index:04d}"
    if record.case_id != expected_id:
        raise ProtocolError(f"{tid}: {record.case_id} is out of sequence; expected {expected_id}")
    values = _io_fields(tid, record, {"result", "raw_hex", *_FONT_LIST_WORD_FIELDS}, {"raw_hex"})
    raw_hex = str(values["raw_hex"])
    if not _FONT_LIST_RAW_RE.fullmatch(raw_hex):
        raise ProtocolError(f"{tid}: {record.case_id} raw_hex is not {FONT_LIST_STYLE_BYTES} bytes")
    raw = bytes.fromhex(raw_hex)
    words = tuple(_int_field(values, f"out{i}") for i in range(10))
    expected = tuple(int.from_bytes(raw[4 * i:4 * i + 4], "little") for i in range(8)) + (
        int.from_bytes(raw[0xA0:0xA4], "little"), int.from_bytes(raw[0xA4:0xA8], "little"))
    if words != expected:
        raise ProtocolError(f"{tid}: {record.case_id} out words disagree with raw_hex")
    return FontListEntry(index, words, raw, record.status == "PASS", _int_field(values, "result"))


def parse_font_list_output(text: str, *, require_complete: bool = True) -> FontListReport:
    """Validate the font-library list stream."""

    tid = FONT_LIST_TEST_ID
    parsed = parse_output(text)
    records = list(parsed.results)
    if not records:
        raise ProtocolError(f"{tid}: empty font-list stream")
    if any(record.test_id != tid for record in records):
        raise ProtocolError(f"{tid}: foreign test_id in font-list stream")
    if records[0].case_id != "font-list-newlib":
        raise ProtocolError(f"{tid}: stream must start with font-list-newlib")
    newlib = _io_fields(tid, records[0], {"result", "out0", "out1", "out2", "out3", "out4"}, set())
    library = _int_field(newlib, "result")
    library_ok = library != 0 and _font_list_error_clean(_int_field(newlib, "out0"))
    if (records[0].status == "PASS") != library_ok:
        raise ProtocolError(f"{tid}: font-list-newlib status disagrees")
    terminal = len(records) > 1 and records[-1].case_id == "font-list-done"
    body = records[1:-1] if terminal else records[1:]
    failures = 0 if library_ok else 1
    count: int | None = None
    requested = 0
    entries: list[FontListEntry] = []
    infos: list[FontListEntry] = []
    donelib_seen = False
    position = 0
    if library == 0:
        if body:
            raise ProtocolError(f"{tid}: records after a library that did not open")
    else:
        if position < len(body):
            record = body[position]
            position += 1
            if record.case_id != "font-list-count":
                raise ProtocolError(f"{tid}: font-list-count must follow font-list-newlib")
            values = _io_fields(tid, record, {"result", "out0", "out1"}, set())
            count = _s32(_int_field(values, "result"))
            requested = _int_field(values, "out1")
            count_ok = (
                0 <= count <= FONT_LIST_ENTRIES_MAX
                and _font_list_error_clean(_int_field(values, "out0"))
            )
            if (record.status == "PASS") != count_ok:
                raise ProtocolError(f"{tid}: font-list-count status disagrees")
            if requested != min(max(count, 0), FONT_LIST_ENTRIES_MAX):
                raise ProtocolError(f"{tid}: font-list-count requested count disagrees with the count")
            if not count_ok:
                failures += 1
        elif require_complete:
            raise ProtocolError(f"{tid}: stream is missing font-list-count")
        if requested > 0 and position < len(body):
            record = body[position]
            position += 1
            if record.case_id != "font-list-list":
                raise ProtocolError(f"{tid}: font-list-list must follow font-list-count")
            values = _io_fields(tid, record, {"result", "out0"}, set())
            if _int_field(values, "out0") != requested:
                raise ProtocolError(f"{tid}: font-list-list requested count disagrees")
            list_ok = _s32(_int_field(values, "result")) >= 0
            if (record.status == "PASS") != list_ok:
                raise ProtocolError(f"{tid}: font-list-list status disagrees")
            if not list_ok:
                failures += 1
            for index in range(requested):
                if position >= len(body):
                    break
                entry = _font_list_entry(tid, body[position], "font-list-entry-", index)
                position += 1
                if entry.ok != list_ok or entry.result != 0:
                    raise ProtocolError(f"{tid}: {body[position - 1].case_id} disagrees with font-list-list")
                entries.append(entry)
            for index in range(requested):
                if position >= len(body):
                    break
                info = _font_list_entry(tid, body[position], "font-info-", index)
                position += 1
                if info.ok != (info.result == 0):
                    raise ProtocolError(f"{tid}: {body[position - 1].case_id} status disagrees")
                if not info.ok:
                    failures += 1
                infos.append(info)
        if position < len(body):
            record = body[position]
            position += 1
            if record.case_id != "font-list-donelib":
                raise ProtocolError(f"{tid}: {record.case_id} is out of sequence; expected font-list-donelib")
            values = _io_fields(tid, record, {"result", "out0", "out1"}, set())
            donelib_ok = _int_field(values, "result") == 0
            if (record.status == "PASS") != donelib_ok:
                raise ProtocolError(f"{tid}: font-list-donelib status disagrees")
            if not donelib_ok:
                failures += 1
            donelib_seen = True
        if position < len(body):
            raise ProtocolError(f"{tid}: unexpected record {body[position].case_id}")
    done_failures: int | None = None
    if terminal:
        values = _io_fields(tid, records[-1],
                            {"result", "out0", "out1", "out2", "out3", "out4", "out5", "out6"}, set())
        if library != 0 and not donelib_seen:
            raise ProtocolError(f"{tid}: font-list-done before font-list-donelib")
        if len(entries) != requested or len(infos) != requested:
            raise ProtocolError(f"{tid}: entries or infos incomplete before font-list-done")
        if (_int_field(values, "out0") != len(entries)
                or _int_field(values, "out1") != sum(1 for info in infos if info.ok)):
            raise ProtocolError(f"{tid}: font-list-done counts disagree")
        if _int_field(values, "out6") != failures:
            raise ProtocolError(f"{tid}: font-list-done failure count disagrees")
        if (records[-1].status == "PASS") != (failures == 0):
            raise ProtocolError(f"{tid}: font-list-done status disagrees")
        done_failures = _int_field(values, "out6")
    elif require_complete:
        raise ProtocolError(f"{tid}: stream is missing font-list-done")
    return FontListReport(parsed, terminal, library, library_ok, count, requested,
                          tuple(entries), tuple(infos), done_failures)


# ---------------------------------------------------------------------------
# PSP-UMDIO-001 bare-device and disc open results (tests/fixtures/psp_oracle/umd_io.h)
#
# umd-state-before, io-open-NNNN for each fixed open, io-dopen-NNNN for each
# fixed dopen, umd-state-after, umdio-done. The path lists below mirror the
# probe source (a test keeps them equal). The default parser records results;
# its explicit measured mode compares the accepted inserted-UMD run below.
# ---------------------------------------------------------------------------

UMDIO_TEST_ID = "PSP-UMDIO-001"
UMDIO_OPENS = (
    ("umd0:", 0x1), ("umd1:", 0x1), ("umd:", 0x1), ("umd0:/", 0x1), ("umd1:/", 0x1),
    ("disc0:", 0x1), ("disc0:/", 0x1), ("disc0:/PSP_GAME", 0x1),
    ("disc0:/PSP_GAME/SYSDIR", 0x1), ("disc0:/UMD_DATA.BIN", 0x1),
    ("umd0:", 0xF0001), ("umd1:", 0xF0001), ("msstor0p1:/", 0x1),
)
UMDIO_DOPENS = ("umd0:", "umd1:", "umd:", "disc0:", "disc0:/", "disc0:/PSP_GAME")
UMDIO_MEASURED_STATE = (0x00000001, 0x00000032)
UMDIO_MEASURED_OPEN_RESULTS = (
    (0x00000003, 0x00000000), (0x00000003, 0x00000000),
    (0x00000003, 0x00000000), (0x00000003, 0x00000000),
    (0x00000003, 0x00000000), (0x80010016, 0xFFFFFFFF),
    (0x80010002, 0xFFFFFFFF), (0x00000003, 0x00000000),
    (0x00000003, 0x00000000), (0x00000003, 0x00000000),
    (0x00000003, 0x00000000), (0x00000003, 0x00000000),
    (0x00000003, 0x00000000),
)
UMDIO_MEASURED_DOPEN_RESULTS = (
    (0x80020325, 0xFFFFFFFF), (0x80020325, 0xFFFFFFFF),
    (0x80020325, 0xFFFFFFFF), (0x80010016, 0xFFFFFFFF),
    (0x00000003, 0x00000000), (0x00000003, 0x00000000),
)


@dataclass(frozen=True)
class UmdIoReport:
    parsed: object
    complete: bool
    before: tuple[int, int] | None
    after: tuple[int, int] | None
    opens: tuple[tuple[str, int, int, int], ...]
    dopens: tuple[tuple[str, int, int], ...]


def parse_umd_io_output(text: str, *, require_complete: bool = True,
                        require_measured: bool = False) -> UmdIoReport:
    """Validate the fixed bare-device stream and optionally its measured run."""

    tid = UMDIO_TEST_ID
    parsed = parse_output(text)
    records = list(parsed.results)
    if any(record.test_id != tid for record in records):
        raise ProtocolError(f"{tid}: foreign test_id in umd-io stream")
    expected = (["umd-state-before"]
                + [f"io-open-{i:04d}" for i in range(len(UMDIO_OPENS))]
                + [f"io-dopen-{i:04d}" for i in range(len(UMDIO_DOPENS))]
                + ["umd-state-after", "umdio-done"])
    observed = [record.case_id for record in records]
    if observed != expected[:len(observed)]:
        raise ProtocolError(f"{tid}: records out of order: {observed}")
    complete = len(observed) == len(expected)
    if not complete and require_complete:
        raise ProtocolError(f"{tid}: stream is missing umdio-done")
    before = after = None
    opens: list[tuple[str, int, int, int]] = []
    dopens: list[tuple[str, int, int]] = []
    for record in records:
        if record.status != "PASS":
            raise ProtocolError(f"{tid}: {record.case_id} must be PASS (results are recorded)")
        if record.case_id.startswith("umd-state-"):
            values = _io_fields(tid, record, {"result", "out0"}, set())
            state = (_int_field(values, "result"), _int_field(values, "out0"))
            if record.case_id == "umd-state-before":
                before = state
            else:
                after = state
        elif record.case_id.startswith("io-open-"):
            values = _io_fields(tid, record, {"result", "out0", "out1", "detail"}, {"detail"})
            path, flags = UMDIO_OPENS[len(opens)]
            if values["detail"] != path or _int_field(values, "out0") != flags:
                raise ProtocolError(f"{tid}: {record.case_id} is not the source's open {path}")
            result = _int_field(values, "result")
            out1 = _int_field(values, "out1")
            if (_s32(result) < 0) != (out1 == 0xFFFFFFFF):
                raise ProtocolError(f"{tid}: {record.case_id} close result disagrees")
            opens.append((path, flags, result, out1))
        elif record.case_id.startswith("io-dopen-"):
            values = _io_fields(tid, record, {"result", "out0", "detail"}, {"detail"})
            path = UMDIO_DOPENS[len(dopens)]
            if values["detail"] != path:
                raise ProtocolError(f"{tid}: {record.case_id} is not the source's dopen {path}")
            result = _int_field(values, "result")
            out0 = _int_field(values, "out0")
            if (_s32(result) < 0) != (out0 == 0xFFFFFFFF):
                raise ProtocolError(f"{tid}: {record.case_id} close result disagrees")
            dopens.append((path, result, out0))
        elif record.case_id == "umdio-done":
            values = _io_fields(tid, record, {"result", "out0", "out1", "out2", "out3", "out4"},
                                set())
            counts = {
                "out0": len(UMDIO_OPENS),
                "out1": sum(1 for item in opens if _s32(item[2]) >= 0),
                "out2": len(UMDIO_DOPENS),
                "out3": sum(1 for item in dopens if _s32(item[1]) >= 0),
                "out4": len(records) - 1,
            }
            if any(_int_field(values, field) != value for field, value in counts.items()):
                raise ProtocolError(f"{tid}: umdio-done counts disagree")
    report = UmdIoReport(parsed, complete, before, after, tuple(opens), tuple(dopens))
    if require_measured:
        if not complete:
            raise ProtocolError(f"{tid}: measured validation requires a complete stream")
        if before != UMDIO_MEASURED_STATE or after != UMDIO_MEASURED_STATE:
            raise ProtocolError(f"{tid}: stream is not the measured inserted-UMD state")
        if tuple((item[2], item[3]) for item in report.opens) != UMDIO_MEASURED_OPEN_RESULTS:
            raise ProtocolError(f"{tid}: sceIoOpen results differ from the measured PSP table")
        if tuple((item[1], item[2]) for item in report.dopens) != UMDIO_MEASURED_DOPEN_RESULTS:
            raise ProtocolError(f"{tid}: sceIoDopen results differ from the measured PSP table")
    return report


# ---------------------------------------------------------------------------
# PSP-UMDRAW-001 raw UMD read/seek observations (tests/fixtures/psp_oracle/umd_io.h)
#
# The parser accepts only the probe's fixed records and scalar fields. Seek
# results are low word then high word; sector-16 reads expose only their first
# eight bytes and an all-zero flag. It never accepts payloads or checksums.
# ---------------------------------------------------------------------------

UMDRAW_TEST_ID = "PSP-UMDRAW-001"
UMDRAW_RAW_FLAGS = 0x000F0001
UMDRAW_READONLY_FLAGS = 0x00000001
UMDRAW_IOFILEMGR_NIDS = (
    0x109F50BC, 0x27EB27B8, 0x3251EA56, 0x42EC03AC, 0x55F4717D,
    0x68963324, 0x6A638D83, 0x810C4BC3, 0xA0B5A7C2, 0xACE946E8,
    0xB29DDF9C, 0xE23EEC33, 0xE3EB004C, 0xEB092469, 0xF27A9C51,
)
UMDRAW_READ_SIZES = (1, 512, 2047, 2048, 2049, 4096, 32768, 0)
UMDRAW_CASES = (
    "umd-state-before", "raw-open-extra",
    "seek-set-0", "seek-set-16", "seek-set-32768", "seek-cur-0", "seek-end-0",
    "seek-set-1", "seek-set-neg1", "seek32-set-0", "seek32-set-16",
    "seek32-set-32768", "seek32-end-0", "pos-advance-seek", "pos-advance-first",
    "pos-advance-second", "pos-advance-cur", "byte-sector16-seek", "byte-sector16-read",
    "size-1-seek", "size-1-read", "size-512-seek", "size-512-read",
    "size-2047-seek", "size-2047-read", "size-2048-seek", "size-2048-read",
    "size-2049-seek", "size-2049-read", "size-4096-seek", "size-4096-read",
    "size-32768-seek", "size-32768-read", "size-0-seek", "size-0-read",
    "unaligned-seek", "unaligned-read", "far-seek", "far-read", "async-seek",
    "async-read", "async-poll", "async-wait", "async-data", "getstat", "raw-close",
    "readonly-open", "readonly-seek-0", "readonly-seek-16", "readonly-seek-32768",
    "readonly-close", "umd-state-after", "umdraw-done",
)
UMDRAW_SEEK64_CASES = frozenset({
    "seek-set-0", "seek-set-16", "seek-set-32768", "seek-cur-0", "seek-end-0",
    "seek-set-1", "seek-set-neg1", "pos-advance-seek", "pos-advance-cur",
    "byte-sector16-seek", "unaligned-seek", "far-seek", "async-seek",
    "readonly-seek-0", "readonly-seek-16", "readonly-seek-32768",
    *(f"size-{size}-seek" for size in UMDRAW_READ_SIZES),
})
UMDRAW_SEEK32_CASES = frozenset({
    "seek32-set-0", "seek32-set-16", "seek32-set-32768", "seek32-end-0",
})
UMDRAW_HEADER_READ_SIZES = {
    "pos-advance-first": 2048,
    "pos-advance-second": 2048,
    "byte-sector16-read": 2048,
    **{f"size-{size}-read": size for size in UMDRAW_READ_SIZES},
    "async-data": 2048,
}


@dataclass(frozen=True)
class UmdRawReadReport:
    parsed: object
    complete: bool
    before: tuple[int, int] | None
    after: tuple[int, int] | None


def parse_umd_raw_read_output(text: str, *, require_complete: bool = True) -> UmdRawReadReport:
    """Validate the fixed read-only raw-UMD stream without asserting PSP semantics."""

    tid = UMDRAW_TEST_ID
    parsed = parse_output(text)
    records = list(parsed.results)
    if any(record.test_id != tid for record in records):
        raise ProtocolError(f"{tid}: foreign test_id in umd-raw-read stream")
    observed = [record.case_id for record in records]
    if len(observed) > len(UMDRAW_CASES) or observed != list(UMDRAW_CASES[:len(observed)]):
        raise ProtocolError(f"{tid}: records out of order: {observed}")
    complete = len(observed) == len(UMDRAW_CASES)
    if not complete and require_complete:
        raise ProtocolError(f"{tid}: stream is missing umdraw-done")

    before = after = None
    for index, record in enumerate(records):
        case_id = record.case_id
        if record.status != "PASS":
            raise ProtocolError(f"{tid}: {case_id} must be PASS (results are observations)")
        if case_id in {"umd-state-before", "umd-state-after"}:
            values = _io_fields(tid, record, {"result", "out0"}, set())
            state = (_int_field(values, "result"), _int_field(values, "out0"))
            if case_id == "umd-state-before":
                before = state
            else:
                after = state
        elif case_id in {"raw-open-extra", "readonly-open"}:
            values = _io_fields(tid, record, {"result", "out0"}, set())
            expected_flags = UMDRAW_RAW_FLAGS if case_id == "raw-open-extra" else UMDRAW_READONLY_FLAGS
            if (_int_field(values, "out0") != expected_flags
                    or _s32(_int_field(values, "result")) < 0):
                raise ProtocolError(f"{tid}: {case_id} did not open read-only with its pinned flags")
        elif case_id in UMDRAW_SEEK64_CASES:
            _io_fields(tid, record, {"result", "out0"}, set())
        elif case_id in UMDRAW_SEEK32_CASES:
            _io_fields(tid, record, {"result"}, set())
        elif case_id in UMDRAW_HEADER_READ_SIZES:
            values = _io_fields(tid, record, {"result", "out0", "out1", "out2", "out3"}, set())
            if _int_field(values, "out2") not in (0, 1):
                raise ProtocolError(f"{tid}: {case_id} has an invalid whole-buffer-zero flag")
            if _int_field(values, "out3") != UMDRAW_HEADER_READ_SIZES[case_id]:
                raise ProtocolError(f"{tid}: {case_id} requested the wrong byte count")
        elif case_id in {"unaligned-read", "far-read", "async-read"}:
            _io_fields(tid, record, {"result"}, set())
        elif case_id in {"async-poll", "async-wait"}:
            _io_fields(tid, record, {"result", "out0", "out1"}, set())
        elif case_id == "getstat":
            _io_fields(tid, record, {"result", "out0", "out1", "out2"}, set())
        elif case_id in {"raw-close", "readonly-close"}:
            values = _io_fields(tid, record, {"result"}, set())
            if _int_field(values, "result") != 0:
                raise ProtocolError(f"{tid}: {case_id} did not close its descriptor")
        elif case_id == "umdraw-done":
            values = _io_fields(tid, record, {"result", "out0"}, set())
            if _int_field(values, "result") != 0 or _int_field(values, "out0") != index:
                raise ProtocolError(f"{tid}: umdraw-done record count disagrees")
    return UmdRawReadReport(parsed, complete, before, after)


# ---------------------------------------------------------------------------
# PSP-CACHE-001 dcache/uncached-alias probe
#
# The record contract is derived from ``tests/fixtures/psp_oracle/probe.c``
# ``run_cache_alias`` at the frozen source commit: four ``defer_record`` calls in
# emission order followed by the ``cache-done`` completion sentinel, all flushed
# by ``flush_deferred(emulated, "PSP-CACHE-001")`` after the last cache-sensitive
# cell.  Nothing here is inherited from an earlier manifest.
#
# ``cache-inval-contrast`` records ``c_stale`` in ``out0`` -- a value that is only
# meaningful while the line written by ``cache-writeback-contrast`` is still
# resident.  It is an observable, not an assertion, and it is only trustworthy
# because the deferred-record buffer keeps every ``host0:`` round trip out of the
# window between those two cells.
# ---------------------------------------------------------------------------

CACHE_EXPECTED_TEST_ID = "PSP-CACHE-001"

CACHE_SEMANTIC_CASES = (
    "cache-alias-init",
    "cache-writeback-contrast",
    "cache-inval-contrast",
    "cache-wball",
)
CACHE_TERMINAL_CASE = "cache-done"

CACHE_SPEC = StreamSpec(
    test_id=CACHE_EXPECTED_TEST_ID,
    semantic_cases=CACHE_SEMANTIC_CASES,
    terminal_case=CACHE_TERMINAL_CASE,
)
CACHE_OUT_COUNTS = {
    "cache-alias-init": 3,
    "cache-writeback-contrast": 3,
    "cache-inval-contrast": 3,
    "cache-wball": 2,
    CACHE_TERMINAL_CASE: 1,
}


@dataclass(frozen=True)
class CacheAliasReport:
    sequence: SequenceReport
    stale_cached_read: int | None
    fresh_cached_read: int | None

    @property
    def complete(self) -> bool:
        return self.sequence.complete

    @property
    def terminal_present(self) -> bool:
        return self.sequence.terminal_present

    @property
    def all_passed(self) -> bool:
        return self.sequence.all_passed

    @property
    def record_count(self) -> int:
        return self.sequence.record_count

    @property
    def results(self):
        return self.sequence.results


def parse_cache_alias_output(
    text: str, *, require_complete: bool = True
) -> CacheAliasReport:
    """Parse a captured PSP-CACHE-001 stream from one channel.

    ``require_complete=True`` is complete-or-error.  ``require_complete=False``
    diagnoses an ordered prefix and can never report ``all_passed``.
    """

    sequence = parse_sequence(text, CACHE_SPEC, require_complete=require_complete)
    _validate_scalar_shape(sequence, CACHE_OUT_COUNTS)
    return CacheAliasReport(
        sequence=sequence,
        stale_cached_read=_observable(sequence, "cache-inval-contrast", "out0"),
        fresh_cached_read=_observable(sequence, "cache-inval-contrast", "out1"),
    )


# ---------------------------------------------------------------------------
# PSP-IO-001 IoFileMgr matrix probe
#
# The record contract is derived from ``tests/fixtures/psp_oracle/probe.c``
# ``run_io_matrix`` at the frozen source commit: six ``defer_record`` calls in
# emission order followed by the ``io-done`` completion sentinel, all flushed by
# ``flush_deferred(emulated, "PSP-IO-001")`` after the last measured IoFileMgr
# operation.  Nothing here is inherited from an earlier manifest.
#
# Every measured value is a raw ``SceUID`` / return code recorded as an
# observable.  This parser asserts the *stream*, not the PSP: a complete strict
# stream establishes that the probe ran to completion and reported its own
# verdicts, which is the precondition for reading those observables at all.
# ---------------------------------------------------------------------------

IO_EXPECTED_TEST_ID = "PSP-IO-001"

# ``run_io_matrix`` cell order.  Cells 2 and 4 are nested under a successful
# open, so a probe that cannot create its scratch file emits fewer records --
# which is precisely why a short stream must never be read as a pass.
IO_SEMANTIC_CASES = (
    "io-open-create",
    "io-write",
    "io-read-verify",
    "io-lseek",
    "io-append",
    "io-errors",
)
IO_TERMINAL_CASE = "io-done"

IO_SPEC = StreamSpec(
    test_id=IO_EXPECTED_TEST_ID,
    semantic_cases=IO_SEMANTIC_CASES,
    terminal_case=IO_TERMINAL_CASE,
    inspection_optional_cases=frozenset({"io-write", "io-lseek"}),
    fail_optional_fields=(
        ("io-read-verify", frozenset({"out1"})),
        ("io-append", frozenset({"out1"})),
    ),
)
IO_OUT_COUNTS = {
    "io-open-create": 1,
    "io-write": 2,
    "io-read-verify": 2,
    "io-lseek": 3,
    "io-append": 2,
    "io-errors": 3,
    IO_TERMINAL_CASE: 1,
}


@dataclass(frozen=True)
class IoMatrixReport:
    sequence: SequenceReport
    open_fd: int | None
    removed_rc: int | None

    @property
    def complete(self) -> bool:
        return self.sequence.complete

    @property
    def terminal_present(self) -> bool:
        return self.sequence.terminal_present

    @property
    def all_passed(self) -> bool:
        return self.sequence.all_passed

    @property
    def incomplete_reason(self) -> str | None:
        return self.sequence.incomplete_reason

    @property
    def record_count(self) -> int:
        return self.sequence.record_count

    @property
    def results(self):
        return self.sequence.results


def parse_io_matrix_output(text: str, *, require_complete: bool = True) -> IoMatrixReport:
    """Parse a captured PSP-IO-001 stream from one channel.

    ``require_complete=True`` is complete-or-error.  ``require_complete=False``
    diagnoses an ordered prefix and can never report ``all_passed``; see
    :func:`tools.psp_oracle.protocol.parse_sequence` for the exact boundary.
    """

    sequence = parse_sequence(text, IO_SPEC, require_complete=require_complete)
    _validate_scalar_shape(sequence, IO_OUT_COUNTS)
    return IoMatrixReport(
        sequence=sequence,
        # out0 of io-open-create is the raw SceUID the probe was handed.  It is
        # only an IoFileMgr observable because no log descriptor is allocated
        # inside the measured window; see the deferred-record buffer in probe.c.
        open_fd=_observable(sequence, "io-open-create", "out0"),
        removed_rc=_observable(sequence, "io-errors", "out2"),
    )


# ---------------------------------------------------------------------------
# PSP-KERNEL-001 mailbox delete/wait measurement
#
# The two ordered semantic rows record raw values from the isolated
# ``mbx-delete-wait`` fixture case.  The parser checks only that the complete
# measurement stream and its exact output fields arrived; none of the observed
# return codes, pointer values, wait states, or timing values are PSP
# expectations.
# ---------------------------------------------------------------------------

MBX_DELETE_WAIT_SPEC = StreamSpec(
    test_id="PSP-KERNEL-001",
    semantic_cases=("mbx-delete-wait", "mbx-timeout-control"),
    terminal_case="mbx-done",
)
MBX_DELETE_WAIT_EXPECTED_FIELDS = {
    "mbx-delete-wait": frozenset(
        {"result", *(f"out{i}" for i in range(26))}
    ),
    "mbx-timeout-control": frozenset(
        {"result", *(f"out{i}" for i in range(8))}
    ),
    "mbx-done": frozenset({"result", "out0"}),
}


@dataclass(frozen=True)
class MbxDeleteWaitReport:
    sequence: SequenceReport

    @property
    def complete(self) -> bool:
        return self.sequence.complete

    @property
    def terminal_present(self) -> bool:
        return self.sequence.terminal_present

    @property
    def all_passed(self) -> bool:
        return self.sequence.all_passed

    @property
    def record_count(self) -> int:
        return self.sequence.record_count

    @property
    def results(self):
        return self.sequence.results


def parse_mbx_delete_wait_output(
    text: str, *, require_complete: bool = True
) -> MbxDeleteWaitReport:
    """Parse one exact mailbox delete/wait observation stream.

    This parser validates stream completeness and exact record fields.  It does
    not qualify transport or PSP semantics; raw API outcomes remain
    observations for later PSP-versus-HLE review, not parser constants.
    """

    sequence = parse_sequence(
        text, MBX_DELETE_WAIT_SPEC, require_complete=require_complete
    )
    for case_id, expected_fields in MBX_DELETE_WAIT_EXPECTED_FIELDS.items():
        record = sequence.results.get(case_id)
        if record is None:
            continue
        _io_fields(MBX_DELETE_WAIT_SPEC.test_id, record, expected_fields, set())
    return MbxDeleteWaitReport(sequence=sequence)


# ---------------------------------------------------------------------------
# PSP-CTRL-001 controller and clock probe (also PSP-SYSTEM-001)
# ---------------------------------------------------------------------------

EXPECTED_TEST_IDS = frozenset({"PSP-CTRL-001", "PSP-SYSTEM-001"})

EXPECTED_SYSTEM_CASES = [
    "ctrl-ts-pairs",
    "ctrl-ts-vcount",
    "clock-snapshot",
    "delay-10ms",
    "ctrl-zero-count",
    "ctrl-peek-read",
]

EXPECTED_CTRL_CASES = [
    "ctrl-clock-freqs",
    "ctrl-delay-calibration",
]


@dataclass(frozen=True)
class CtrlClockReport:
    raw_record_count: int
    cpu_freq_mhz: int
    bus_freq_mhz: int
    delay_measured_us: int
    complete: bool
    all_passed: bool
    results: dict[str, TestResult]


def parse_ctrl_clock_output(text: str, *, require_complete: bool = True) -> CtrlClockReport:
    """Parse and validate a captured PSP-CTRL-001 or PSP-SYSTEM-001 stream.

    ``require_complete`` decides whether an incomplete stream raises or is
    returned for inspection; it never relaxes a verdict.  ``complete`` is
    computed from the observed case sequence and gates ``all_passed`` in both
    modes, so a partial stream can never report ``all_passed``.
    """
    parsed = parse_output(text)
    ordered_results: list[TestResult] = []
    seen: set[str] = set()
    active_test_id: str | None = None
    expected_cases: list[str] | None = None

    for r in parsed.results:
        if r.test_id not in EXPECTED_TEST_IDS:
            raise ProtocolError(f"foreign ctrl/clock test_id in stream: {r.test_id}")
        if active_test_id is None:
            active_test_id = r.test_id
            expected_cases = (
                EXPECTED_SYSTEM_CASES if active_test_id == "PSP-SYSTEM-001" else EXPECTED_CTRL_CASES
            )
        elif r.test_id != active_test_id:
            raise ProtocolError(f"mixed test_ids in stream: {active_test_id} and {r.test_id}")
        if expected_cases is None or r.case_id not in expected_cases:
            raise ProtocolError(f"unexpected ctrl/clock case: {r.case_id}")
        if r.case_id in seen:
            raise ProtocolError(f"duplicate ctrl/clock case: {r.case_id}")
        seen.add(r.case_id)
        ordered_results.append(r)

    if not ordered_results or active_test_id is None:
        raise ProtocolError("missing required ctrl/clock test records")

    assert expected_cases is not None
    results = {r.case_id: r for r in ordered_results}
    actual_order = [r.case_id for r in ordered_results]

    if require_complete:
        if actual_order != expected_cases:
            missing = [cid for cid in expected_cases if cid not in results]
            if missing:
                raise ProtocolError(f"ctrl/clock stream incomplete, missing: {missing}")
            extra = [cid for cid in actual_order if cid not in expected_cases]
            if extra:
                raise ProtocolError(f"ctrl/clock stream contains unexpected cases: {extra}")
            raise ProtocolError(
                f"ctrl/clock cases out of order: expected {expected_cases}, got {actual_order}"
            )
    else:
        expected_indices = {cid: idx for idx, cid in enumerate(expected_cases)}
        indices = [expected_indices.get(cid, -1) for cid in actual_order if cid in expected_indices]
        if any(indices[i] > indices[i + 1] for i in range(len(indices) - 1)):
            raise ProtocolError(f"ctrl/clock cases out of order: {actual_order}")

    cpu_mhz = 0
    bus_mhz = 0
    delay_us = 0

    if "ctrl-clock-freqs" in results:
        v = dict(results["ctrl-clock-freqs"].values)
        cpu_mhz = int(v.get("out0", "0"), 0)
        bus_mhz = int(v.get("out1", "0"), 0)

    if "clock-snapshot" in results:
        v = dict(results["clock-snapshot"].values)
        cpu_mhz = int(v.get("out5", "0"), 0)
        bus_mhz = cpu_mhz // 2 if cpu_mhz > 0 else 0

    if "ctrl-delay-calibration" in results:
        v = dict(results["ctrl-delay-calibration"].values)
        delay_us = int(v.get("out0", "0"), 0)

    if "delay-10ms" in results:
        v = dict(results["delay-10ms"].values)
        delay_us = int(v.get("out2", "0"), 0)

    # Completeness is a property of the observed case sequence, never of the
    # caller's strictness flag.
    complete = actual_order == expected_cases
    all_passed = complete and all(r.status == "PASS" for r in results.values())

    return CtrlClockReport(
        raw_record_count=len(parsed.results),
        cpu_freq_mhz=cpu_mhz,
        bus_freq_mhz=bus_mhz,
        delay_measured_us=delay_us,
        complete=complete,
        all_passed=all_passed,
        results=results,
    )


# ---------------------------------------------------------------------------
# PSP-FPU-001 vector probe
# ---------------------------------------------------------------------------

FPU_EXPECTED_TEST_ID = "PSP-FPU-001"
EXPECTED_CELLS = [
    "fpu-boot-fcr31",
    "fpu-cvt-rm0",
    "fpu-cvt-rm1",
    "fpu-cvt-rm2",
    "fpu-cvt-rm3",
    "fpu-ccast-trunc",
    "fpu-cvt-s-w",
    "fpu-flag-overflow",
    "fpu-flag-div0",
    "fpu-flag-invalid",
    "fpu-flag-underflow",
    "fpu-flag-inexact",
    "fpu-ftz-contrast",
    "fpu-signed-zero",
    "fpu-nan-payload",
    "fpu-done",
]

# ``fpu-done`` is the terminal completion sentinel, not a measurement.  It is
# never counted as a semantic cell, and it carries the number of semantic cells
# the probe believes it executed in ``out0``.  The probe emits cells 0..14 and
# then reports 15, so the sentinel is cross-checkable against the protocol.
TERMINAL_CELL = "fpu-done"
SEMANTIC_CELLS = [cid for cid in EXPECTED_CELLS if cid != TERMINAL_CELL]
FPU_EXPECTED_TERMINAL_COUNT = len(SEMANTIC_CELLS)
FPU_SPEC = StreamSpec(
    test_id=FPU_EXPECTED_TEST_ID,
    semantic_cases=tuple(SEMANTIC_CELLS),
    terminal_case=TERMINAL_CELL,
)


@dataclass(frozen=True)
class FpuVectorReport:
    raw_record_count: int
    cell_count: int
    boot_fcr31: int
    trap_enables: int
    ftz_contrast_delta: int
    complete: bool
    terminal_present: bool
    all_passed: bool
    results: dict[str, TestResult]


def parse_fpu_vector_output(text: str, *, require_complete: bool = True) -> FpuVectorReport:
    """Parse and validate a captured PSP-FPU-001 probe stream.

    ``require_complete=True`` is complete-or-error: an incomplete, reordered or
    over-long cell sequence raises :class:`ProtocolError`.

    ``require_complete=False`` permits *inspection* of an ordered prefix so a
    truncated capture can still be classified.  It does not relax any verdict:
    ``complete`` is computed from the cell sequence alone and ``all_passed``
    is gated on it in both modes, so a partial stream can never report
    ``all_passed``.  Presence of the ``fpu-done`` terminal record is reported
    separately as ``terminal_present`` and never substitutes for completeness --
    a probe that emits its terminal record after losing middle records is
    exactly the shape the transport defect produces.
    """
    sequence = parse_sequence(text, FPU_SPEC, require_complete=require_complete)
    fpu_results = sequence.results

    if "fpu-boot-fcr31" not in fpu_results:
        raise ProtocolError("missing required fpu-boot-fcr31 diagnostic cell")

    boot_rec = fpu_results["fpu-boot-fcr31"]
    val_dict = dict(boot_rec.values)
    boot_fcr = int(val_dict.get("result", "0"), 0)
    enables = (boot_fcr >> 7) & 0x1F

    ftz_delta = 0
    if "fpu-ftz-contrast" in fpu_results:
        ftz_rec = fpu_results["fpu-ftz-contrast"]
        ftz_dict = dict(ftz_rec.values)
        ftz_delta = int(ftz_dict.get("result", "0"), 0)

    # Completeness is a property of the observed cell sequence, never of the
    # caller's strictness flag.  ``require_complete`` only decides whether an
    # incomplete stream raises or is returned for inspection.
    complete = sequence.complete
    terminal_present = sequence.terminal_present
    all_passed = sequence.all_passed

    return FpuVectorReport(
        raw_record_count=sequence.record_count,
        cell_count=len(fpu_results),
        boot_fcr31=boot_fcr,
        trap_enables=enables,
        ftz_contrast_delta=ftz_delta,
        complete=complete,
        terminal_present=terminal_present,
        all_passed=all_passed,
        results=fpu_results,
    )


# ---------------------------------------------------------------------------
# PSP-PHASEB-001 resident money-launch probe
# ---------------------------------------------------------------------------

PHASEB_EXPECTED_TEST_ID = "PSP-PHASEB-001"

SECTION_A_CASES = [
    "ED2-R77", "ED2-R00", "ED2-RNEG", "ED2-RERR",
    "ED2-X77", "ED2-X00", "ED2-XNEG", "ED2-XERR",
    "ED2-D77", "ED2-D00", "ED2-DNEG", "ED2-DERR",
]

SECTION_B_CASES = [
    "MTX-CR-INIT0", "MTX-CR-INIT1", "MTX-CR-BADATTR", "MTX-CR-BADCNT", "MTX-CR-REC",
    "MTX-LK-UNCONT", "MTX-LK-NOREC", "MTX-UL-UNCONT", "MTX-LK-REC", "MTX-UL-NOTOWN",
    "MTX-TRY-LOCK", "MTX-TRY-FAIL", "MTX-TO-ZERO", "MTX-TO-FINITE",
    "MTX-CANCEL", "MTX-DEL-WAKE", "MTX-WAIT-FIFO", "MTX-WAIT-PRIO",
    "LWM-CR-LK-UL",
]

SECTION_C_CASES = [
    "CB-ORDINARY-EXEC", "CB-STACK-LOC", "CB-STACK-DELTA",
    "CB-REG-PRESERVE", "CB-NESTED-DEPTH2", "CB-FCR31",
]

SECTION_D_CASES = [
    "GE-CB-FIRED", "GE-CB-THREAD", "GE-CB-STACK", "GE-CB-CLEANUP",
]

SUMMARY_CASE = "PHASEB-COMPLETE"
EXPECTED_ALL_CASES = SECTION_C_CASES + SECTION_D_CASES + SECTION_B_CASES + SECTION_A_CASES
EXPECTED_ORDERED_CASES = EXPECTED_ALL_CASES + [SUMMARY_CASE]

# ``PHASEB-COMPLETE`` is the terminal completion sentinel, never a semantic
# measurement.  It carries the number of semantic cases the probe believes it
# executed in ``out0`` (41 = 6 C + 4 D + 19 B + 12 A).
PHASEB_SPEC = StreamSpec(
    test_id=PHASEB_EXPECTED_TEST_ID,
    semantic_cases=tuple(EXPECTED_ALL_CASES),
    terminal_case=SUMMARY_CASE,
)


@dataclass(frozen=True)
class PhaseBReport:
    raw_record_count: int
    section_a_count: int
    section_b_count: int
    section_c_count: int
    section_d_count: int
    summary_present: bool
    completed: bool
    all_passed: bool
    results: dict[str, TestResult]


def parse_phaseb_output(text: str, *, require_complete: bool = True) -> PhaseBReport:
    """Parse and validate a captured PSP-PHASEB-001 stream.

    ``require_complete=True`` is complete-or-error.  ``require_complete=False``
    permits *inspection* of an ordered prefix after a crash, and nothing more:
    ``completed`` means the exact 42-record C-D-B-A + summary sequence was
    observed, and ``all_passed`` is gated on it in both modes.  The presence of
    the ``PHASEB-COMPLETE`` summary record is reported separately as
    ``summary_present`` and never substitutes for completeness.
    """
    sequence = parse_sequence(text, PHASEB_SPEC, require_complete=require_complete)
    results = sequence.results

    sec_a = sum(1 for cid in SECTION_A_CASES if cid in results)
    sec_b = sum(1 for cid in SECTION_B_CASES if cid in results)
    sec_c = sum(1 for cid in SECTION_C_CASES if cid in results)
    sec_d = sum(1 for cid in SECTION_D_CASES if cid in results)

    completed = sequence.complete
    all_passed = sequence.all_passed

    return PhaseBReport(
        raw_record_count=sequence.record_count,
        section_a_count=sec_a,
        section_b_count=sec_b,
        section_c_count=sec_c,
        section_d_count=sec_d,
        summary_present=sequence.terminal_present,
        completed=completed,
        all_passed=all_passed,
        results=results,
    )
