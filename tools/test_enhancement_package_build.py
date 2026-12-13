# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Build-side tests for tools/enhancement_package.py: data rescale, CSV data files,
data-file lookup, draft timing packages and the ELF readers.

Every package, address, word and digest here is synthetic and project-authored; no
executable or game data is read. Each test calls the production build path and
asserts the exact refusal or the exact generated output.
"""

from __future__ import annotations

import copy
import hashlib
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import enhancement_package
from enhancement_package import (
    EnhancementPackageError,
    plan_float_pair_rewrite,
    plan_site_rewrite,
    verify_and_resolve_sites,
    compute_package_digest,
    compute_stock_words_digest,
    draft_package_declaration,
    draft_timing_package,
    elf_constant_reader,
    elf_readers,
    find_data_file,
    plan_data_value,
    transform_data_file,
    validate_package,
    verify_and_resolve_data_sites,
)

def _i(op: int, rs: int, rt: int, imm: int) -> int:
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)

def _jal(target: int) -> int:
    return (0x03 << 26) | ((target >> 2) & 0x3FFFFFF)

def _program(blocks: dict[int, list[int]]) -> dict[int, int]:
    return {base + 4 * i: w for base, ws in blocks.items() for i, w in enumerate(ws)}

_NOP, _JR_RA = 0, 0x03E00008
_ZERO, _AT, _V0, _V1, _A0, _A1, _A2, _SP = 0, 1, 2, 3, 4, 5, 6, 29

# Display-wait NIDs a draft is built from (synthetic stub addresses).
_STUB_WAIT, _STUB_MULTI, _STUB_MULTI_CB = 0x9008, 0x9010, 0x9018
_IMP_WAIT = 0x984C27E7
_IMP_MULTI = 0x40F1469C
_IMP_MULTI_CB = 0x77ED8B3A
_IMP_WAIT_PLAIN = 0x36CDFADE

def _data_pkg(data_sites: list[dict[str, Any]]) -> dict[str, Any]:
    return {
        "schema_version": 1, "id": "synth.data", "display_name": "Synthetic data", "version": "1.0.0",
        "category": "timing_frame_presentation", "target_title_id": "synthetic-allegrex-v1",
        "game_version": "1.00", "executable_sha256": "a" * 64, "capabilities": ["count_x2"],
        "rng_policy": {"mode": "subtick_30hz", "reason": "Every roll stays on alternate updates."},
        "sites": [{"id": "S1", "function": "f", "insn_offset": 0,
                   "stock_digest": "b" * 64, "transform": "count_x2"}],
        "data_sites": data_sites,
    }

def _csv_entry(csv: bytes, cells: list[dict[str, Any]]) -> dict[str, Any]:
    return {"id": "F1", "path": "data/p/t.csv", "sha256": hashlib.sha256(csv).hexdigest(),
            "format": "csv", "header_row": 0, "first_data_row": 1, "cells": cells}

def _counter_title() -> dict[int, int]:
    handler = [
        _i(0x0F, 0, _V1, 0x0031), _i(0x23, _V1, _A1, 0x105C),
        _i(0x0F, 0, _A0, 0x0031),
        _i(0x09, _A1, _A1, 1),
        _i(0x2B, _A0, _A1, 0x105C), _JR_RA, _NOP,
    ]
    wait = [
        _jal(_STUB_WAIT), _NOP,
        _i(0x0F, 0, _V0, 0x0031), _i(0x23, _V0, _V0, 0x105C),
        _i(0x0B, _V0, _AT, 2),
        _i(0x05, _AT, 0, -6 & 0xFFFF), _NOP,
        _i(0x0F, 0, _V0, 0x0031), _i(0x2B, _V0, _ZERO, 0x105C),
        _JR_RA, _NOP,
    ]
    return _program({0x1000: handler, 0x1200: wait,
                     0x1300: [_jal(0x1200), _NOP, _JR_RA, _NOP],
                     0x1400: [_jal(0x1300), _NOP, _JR_RA, _NOP]})

class _StubElf:
    """Just enough of analyze.Elf for elf_readers / elf_constant_reader.

    Sections use the analyze.Elf keys (addr, size, flags, typ, off); segments use
    (type, vaddr, memsz, filesz, off). ``reloc`` is None: addresses are as placed.
    """

    def __init__(self, sections: list[dict[str, Any]], segments: list[dict[str, Any]],
                 mem: dict[int, int]) -> None:
        self.sections = sections
        self.segments = segments
        self.mem = mem
        self.reloc = None

    def read_at_vaddr(self, addr: int, count: int) -> bytes | None:
        out = bytearray()
        for i in range(count):
            if addr + i not in self.mem:
                return None
            out.append(self.mem[addr + i])
        return bytes(out)

_RODATA_STOCK = struct.pack("<f", 1.25)

def _stub_elf(section_flags: int, section_name: str = ".rodata") -> _StubElf:
    mem = {0x2000 + i: b for i, b in enumerate(_RODATA_STOCK)}
    sections = [{"addr": 0x2000, "size": 4, "flags": section_flags, "typ": 1,
                 "off": 0x2000, "nm": section_name}]
    segments = [{"type": 1, "vaddr": 0x2000, "memsz": 0x100, "filesz": 0x100, "off": 0x2000}]
    return _StubElf(sections, segments, mem)

class TestDataDraftGaps(unittest.TestCase):
    """Build rules the validation tests do not reach: exact reshaped data bytes,
    cross-symbol overlap at build time, CSV row rules, draft recognition limits,
    digest exactness and the ELF reader bounds."""

    # -- plan_data_value ----------------------------------------------------

    def test_plan_data_value_nonfinite_f32_is_refused_exactly(self) -> None:
        for transform in ("count_x2", "step_x0.5"):
            for value in (float("nan"), float("inf"), float("-inf")):
                with self.subTest(transform=transform, value=value):
                    with self.assertRaises(ValueError) as ctx:
                        plan_data_value(transform, "f32", struct.pack("<f", value))
                    self.assertEqual(str(ctx.exception), f"float {value!r} is not finite")

    def test_plan_data_value_f32_x3_exact_output(self) -> None:
        self.assertEqual(plan_data_value("f32_x3", "f32", struct.pack("<f", 2.0)),
                         struct.pack("<f", 6.0))
        self.assertEqual(plan_data_value("f32_x3", "f32", struct.pack("<f", -0.5)),
                         struct.pack("<f", -1.5))
        with self.assertRaises(ValueError) as ctx:
            plan_data_value("f32_x3", "s32", struct.pack("<i", 3))
        self.assertEqual(str(ctx.exception), "f32_x3 needs a float, not s32")

    def test_plan_data_value_accel_and_interval_bounds(self) -> None:
        self.assertEqual(plan_data_value("accel_x0.25", "s16", struct.pack("<h", 8)),
                         struct.pack("<h", 2))
        with self.assertRaises(ValueError) as ctx:
            plan_data_value("accel_x0.25", "s16", struct.pack("<h", 10))
        self.assertEqual(str(ctx.exception), "s16 10 has no exact rescale")
        for value in (0.0, 1.0):
            with self.subTest(value=value):
                with self.assertRaises(ValueError) as ctx:
                    plan_data_value("decay_k_to_1-sqrt(1-k)", "f32", struct.pack("<f", value))
                self.assertEqual(str(ctx.exception), f"{value!r} is outside (0, 1)")
        with self.assertRaises(ValueError) as ctx:
            plan_data_value("retention_m_to_sqrt(m)", "s32", struct.pack("<i", 1))
        self.assertEqual(str(ctx.exception), "retention_m_to_sqrt(m) needs a float, not s32")

    def test_digests_are_exact_and_refuse_empty_words(self) -> None:
        with self.assertRaises(ValueError) as ctx:
            compute_stock_words_digest([])
        self.assertEqual(str(ctx.exception), "words must not be empty")
        # Words are folded to 32 bits before hashing.
        self.assertEqual(compute_stock_words_digest([0x100000001, -1]),
                         compute_stock_words_digest([1, 0xFFFFFFFF]))
        self.assertEqual(compute_stock_words_digest([0x24020002]),
                         hashlib.sha256(struct.pack("<I", 0x24020002)).hexdigest())
        # Canonical JSON: sorted keys, no spaces.
        self.assertEqual(compute_package_digest({"b": 1, "a": 2}),
                         hashlib.sha256(b'{"a":2,"b":1}').hexdigest())
        self.assertEqual(compute_package_digest({"a": 1}),
                         hashlib.sha256(b'{"a":1}').hexdigest())

    # -- verify_and_resolve_data_sites ---------------------------------------

    def test_data_sites_digest_mismatch_exact_message(self) -> None:
        stock = struct.pack("<2i", 15, 45)
        site = {"id": "D1", "symbol": "table", "offset": 4, "type": "s32", "count": 2,
                "stock_digest": "0" * 64, "transform": "count_x2"}
        actual = hashlib.sha256(stock).hexdigest()
        with self.assertRaises(EnhancementPackageError) as ctx:
            verify_and_resolve_data_sites(_data_pkg([site]), symbol_to_addr={"table": 0x100},
                                          read_data_fn=lambda a, n: stock)
        self.assertEqual(str(ctx.exception),
                         "data_sites[0](D1).stock_digest: Stock data digest mismatch at table+4 "
                         f"(fail-closed refusal): expected {'0' * 64}, got {actual}")

    def test_data_sites_short_read_and_bad_element_exact_messages(self) -> None:
        stock = struct.pack("<2i", 15, 45)
        site = {"id": "D1", "symbol": "table", "offset": 4, "type": "s32", "count": 2,
                "stock_digest": hashlib.sha256(stock).hexdigest(), "transform": "count_x2"}
        with self.assertRaises(EnhancementPackageError) as ctx:
            verify_and_resolve_data_sites(_data_pkg([site]), symbol_to_addr={"table": 0x100},
                                          read_data_fn=lambda a, n: stock[:4])
        self.assertEqual(str(ctx.exception),
                         "data_sites[0](D1): table+4 is not 8 bytes of initialised data (fail-closed refusal)")
        bad_stock = struct.pack("<2i", 4, 7)
        bad_site = {"id": "D1", "symbol": "table", "offset": 0, "type": "s32", "count": 2,
                    "stock_digest": hashlib.sha256(bad_stock).hexdigest(), "transform": "step_x0.5"}
        with self.assertRaises(EnhancementPackageError) as ctx:
            verify_and_resolve_data_sites(_data_pkg([bad_site]), symbol_to_addr={"table": 0x100},
                                          read_data_fn=lambda a, n: bad_stock)
        self.assertEqual(str(ctx.exception),
                         "data_sites[0](D1): element 1: s32 7 has no exact rescale (fail-closed refusal)")

    def test_data_sites_cross_symbol_overlap_and_adjacent_sites(self) -> None:
        # Validation only refuses an overlap on one symbol; the build refuses any overlap.
        stock = struct.pack("<2i", 15, 45)
        da = {"id": "DA", "symbol": "ta", "offset": 0, "type": "s32", "count": 2,
              "stock_digest": hashlib.sha256(stock).hexdigest(), "transform": "count_x2"}
        db = {"id": "DB", "symbol": "tb", "offset": 0, "type": "s32", "count": 1,
              "stock_digest": hashlib.sha256(struct.pack("<i", 15)).hexdigest(), "transform": "count_x2"}
        pkg = _data_pkg([da, db])
        validate_package(copy.deepcopy(pkg))
        with self.assertRaises(EnhancementPackageError) as ctx:
            verify_and_resolve_data_sites(pkg, symbol_to_addr={"ta": 0x100, "tb": 0x104},
                                          read_data_fn=lambda a, n: {0x100: stock, 0x104: stock[:4]}.get(a))
        self.assertEqual(str(ctx.exception),
                         "data_sites: data sites DA and DB overlap (fail-closed refusal)")
        # Sites that only touch do not overlap, and the result is sorted by address, not by id:
        # the entry with the later id sits at the lower offset.
        d_low = {"id": "D2", "symbol": "table", "offset": 4, "type": "s32", "count": 2,
                 "stock_digest": hashlib.sha256(stock).hexdigest(), "transform": "count_x2"}
        d_high = {"id": "D1", "symbol": "table", "offset": 12, "type": "s32", "count": 1,
                  "stock_digest": hashlib.sha256(struct.pack("<i", 7)).hexdigest(), "transform": "count_x2"}
        image = {0x104: stock, 0x10C: struct.pack("<i", 7)}
        resolved = verify_and_resolve_data_sites(_data_pkg([d_high, d_low]), symbol_to_addr={"table": 0x100},
                                                 read_data_fn=lambda a, n: image.get(a))
        self.assertEqual([e["id"] for e in resolved], ["D2", "D1"])
        self.assertEqual([e["addr"] for e in resolved], [0x104, 0x10C])
        self.assertEqual(resolved[1]["data"], struct.pack("<i", 14))

    # -- transform_data_file / CSV cells -------------------------------------

    def test_csv_no_data_rows_and_short_row_refusals(self) -> None:
        with self.assertRaises(EnhancementPackageError) as ctx:
            transform_data_file(_csv_entry(b"K,A", [{"column": "A", "transform": "count_x2"}]), b"K,A")
        self.assertEqual(str(ctx.exception),
                         "data_files(F1): data/p/t.csv has no data rows (fail-closed refusal)")
        short = b"K,A,B\nx,3\n"
        with self.assertRaises(EnhancementPackageError) as ctx:
            transform_data_file(_csv_entry(short, [{"column": "B", "transform": "count_x2"}]), short)
        self.assertEqual(str(ctx.exception),
                         "data_files(F1): line 2 has no column 'B' (fail-closed refusal)")

    def test_csv_duplicate_header_and_exponent_or_plus_cells_refused(self) -> None:
        dup = b"A,A\nx,3\n"
        with self.assertRaises(EnhancementPackageError) as ctx:
            transform_data_file(_csv_entry(dup, [{"column": "A", "transform": "count_x2"}]), dup)
        self.assertEqual(str(ctx.exception),
                         "data_files(F1): column 'A' is not exactly one header of data/p/t.csv (fail-closed refusal)")
        for cell_bytes in (b"1e3", b"+5"):
            with self.subTest(cell=cell_bytes):
                csv = b"K,A\nx," + cell_bytes + b"\n"
                with self.assertRaises(EnhancementPackageError) as ctx:
                    transform_data_file(_csv_entry(csv, [{"column": "A", "transform": "count_x2"}]), csv)
                self.assertEqual(str(ctx.exception),
                                 f"data_files(F1): line 2, column 'A': cell {cell_bytes!r} is not a plain "
                                 "decimal number (fail-closed refusal)")

    def test_csv_typed_rescale_overflow_and_decay_on_integer_cell(self) -> None:
        csv = b"K,A\nx,128\n"
        cell = {"column": "A", "type": "u8", "transform": "count_x2"}
        with self.assertRaises(EnhancementPackageError) as ctx:
            transform_data_file(_csv_entry(csv, [cell]), csv)
        self.assertEqual(str(ctx.exception),
                         "data_files(F1): line 2, column 'A': u8 cell 128 rescales to 256, out of range "
                         "(fail-closed refusal)")
        csv2 = b"K,A\nx,1\n"
        with self.assertRaises(EnhancementPackageError) as ctx:
            transform_data_file(_csv_entry(csv2, [{"column": "A",
                                                    "transform": "decay_k_to_1-sqrt(1-k)"}]), csv2)
        self.assertEqual(str(ctx.exception),
                         "data_files(F1): line 2, column 'A': decay_k_to_1-sqrt(1-k) needs a decimal cell, "
                         "not the integer 1 (fail-closed refusal)")

    def test_csv_rows_index_skips_blank_lines_and_empty_rows_selects_nothing(self) -> None:
        csv = b"K,A\nx,3\n\ny,4\n"
        out = transform_data_file(_csv_entry(csv, [{"column": "A", "transform": "count_x2", "rows": [1]}]), csv)
        self.assertEqual(out, b"K,A\nx,3\n\ny,8\n")
        out = transform_data_file(_csv_entry(csv, [{"column": "A", "transform": "count_x2", "rows": []}]), csv)
        self.assertEqual(out, csv)

    def test_csv_row_index_equal_to_the_data_row_count_is_refused(self) -> None:
        # Two data rows are indexed 0 and 1: row 2 is the first one past the end.
        csv = b"K,A\nx,3\ny,4\n"
        for row in (2, 5):
            with self.subTest(row=row):
                cell = {"column": "A", "transform": "count_x2", "rows": [row]}
                with self.assertRaises(EnhancementPackageError) as ctx:
                    transform_data_file(_csv_entry(csv, [cell]), csv)
                self.assertEqual(str(ctx.exception),
                                 f"data_files(F1): row {row} is past the last data row (fail-closed refusal)")
        last = {"column": "A", "transform": "count_x2", "rows": [1]}
        self.assertEqual(transform_data_file(_csv_entry(csv, [last]), csv), b"K,A\nx,3\ny,8\n")

    # -- find_data_file -------------------------------------------------------

    def test_find_data_file_suffix_match_and_exact_refusal(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            deep = root / "x" / "data" / "p"
            deep.mkdir(parents=True)
            (deep / "t.csv").write_bytes(b"deep")
            shallow = root / "data" / "p"
            shallow.mkdir(parents=True)
            (shallow / "t.csv").write_bytes(b"shallow")
            # A shorter disc path matches the tail of a deeper file's path.
            entry = {"id": "F1", "path": "p/t.csv", "sha256": hashlib.sha256(b"shallow").hexdigest()}
            self.assertEqual(find_data_file(entry, root), b"shallow")
            missing = {"id": "F1", "path": "data/p/t.csv", "sha256": "0" * 64}
            with self.assertRaises(EnhancementPackageError) as ctx:
                find_data_file(missing, root)
            self.assertEqual(str(ctx.exception),
                             "data_files(F1): No file data/p/t.csv with sha256 " + "0" * 64 +
                             " under the title's data (fail-closed refusal)")

    # -- draft_timing_package / draft_package_declaration ---------------------

    def test_draft_wait_multi_variants_recognised(self) -> None:
        # The count 2 in the delay slot, as ori, and with the CB NID all explain the wait.
        cases = (
            ("delay-slot", _program({0x2000: [_jal(_STUB_MULTI), _i(0x09, _ZERO, _A0, 2), _JR_RA, _NOP]}),
             _STUB_MULTI, _IMP_MULTI, "sceDisplayWaitVblankStartMulti", 0x2004),
            ("ori", _program({0x2000: [_i(0x0D, _ZERO, _A0, 2), _jal(_STUB_MULTI), _NOP, _JR_RA, _NOP]}),
             _STUB_MULTI, _IMP_MULTI, "sceDisplayWaitVblankStartMulti", 0x2000),
            ("cb-nid", _program({0x2000: [_i(0x09, _ZERO, _A0, 2), _jal(_STUB_MULTI_CB), _NOP, _JR_RA, _NOP]}),
             _STUB_MULTI_CB, _IMP_MULTI_CB, "sceDisplayWaitVblankStartMultiCB", 0x2000),
        )
        for name, words, stub, nid, api, address in cases:
            with self.subTest(name=name):
                draft = draft_timing_package(words, {stub: nid}, function_starts=[0x2000])
                self.assertEqual([(s["kind"], s["address"], s["api"]) for s in draft["pacing_sites"]],
                                 [("wait_multi_2", address, api)])
                self.assertEqual(draft["unexplained_waits"], [])

    def test_draft_wait_multi_wrong_count_and_overwrite_stay_unexplained(self) -> None:
        wrong = _program({0x2000: [_i(0x09, _ZERO, _A0, 3), _jal(_STUB_MULTI), _NOP, _JR_RA, _NOP]})
        draft = draft_timing_package(wrong, {_STUB_MULTI: _IMP_MULTI}, function_starts=[0x2000])
        self.assertEqual(draft["pacing_sites"], [])
        self.assertEqual(draft["unexplained_waits"],
                         [{"call": 0x2004, "function": 0x2000, "api": "sceDisplayWaitVblankStartMulti"}])
        # A load into $a0 between the 2 and the call clobbers the count: no pacing site.
        clobbered = _program({0x2000: [_i(0x09, _ZERO, _A0, 2), _i(0x23, _ZERO, _A0, 0),
                                        _jal(_STUB_MULTI), _NOP, _JR_RA, _NOP]})
        draft = draft_timing_package(clobbered, {_STUB_MULTI: _IMP_MULTI}, function_starts=[0x2000])
        self.assertEqual(draft["pacing_sites"], [])
        self.assertEqual([w["call"] for w in draft["unexplained_waits"]], [0x2008])

    def test_draft_plain_wait_nids_are_unexplained_by_name(self) -> None:
        words = _program({0x2000: [_jal(_STUB_WAIT), _NOP, _JR_RA, _NOP]})
        draft = draft_timing_package(words, {_STUB_WAIT: _IMP_WAIT_PLAIN}, function_starts=[0x2000])
        self.assertEqual(draft["unexplained_waits"],
                         [{"call": 0x2000, "function": 0x2000, "api": "sceDisplayWaitVblank"}])

    def test_draft_poll_needs_increment_of_1_and_compare_with_2(self) -> None:
        for name, mutate in (
            ("increment-by-2", {0x100C: _i(0x09, _A1, _A1, 2)}),
            ("compare-with-3", {0x1210: _i(0x0B, _V0, _AT, 3)}),
        ):
            with self.subTest(name=name):
                words = _counter_title()
                words.update(mutate)
                self.assertEqual(draft_timing_package(words, {_STUB_WAIT: _IMP_WAIT})["pacing_sites"], [])
        # slti (not only sltiu) with 2 still recognises the poll.
        words = _counter_title()
        words[0x1210] = _i(0x0A, _V0, _AT, 2)
        sites = draft_timing_package(words, {_STUB_WAIT: _IMP_WAIT})["pacing_sites"]
        self.assertEqual([(s["kind"], s["address"]) for s in sites], [("vblank_counter_poll", 0x1210)])
        # Without the sw zero that clears the counter there is no poll either.
        words = _counter_title()
        words[0x1220] = _NOP
        self.assertEqual(draft_timing_package(words, {_STUB_WAIT: _IMP_WAIT})["pacing_sites"], [])

    def test_draft_two_multi_sites_one_caller_package_shape(self) -> None:
        words = _program({
            0x2000: [_i(0x09, _ZERO, _A0, 2), _jal(_STUB_MULTI), _NOP,
                     _i(0x09, _ZERO, _A0, 2), _jal(_STUB_MULTI), _NOP, _JR_RA, _NOP],
            0x2100: [_jal(0x2000), _NOP, _JR_RA, _NOP],
        })
        draft = draft_timing_package(words, {_STUB_MULTI: _IMP_MULTI}, function_starts=[0x2000, 0x2100])
        self.assertEqual([s["insn_offset"] for s in draft["pacing_sites"]], [0, 12])
        package, symbols = draft_package_declaration(
            draft, words, package_id="synth-60hz", title_id="synthetic-allegrex-v1",
            executable_sha256="a" * 64, game_version="1.00")
        validate_package(package)
        self.assertEqual([s["id"] for s in package["sites"]], ["pacing_1", "pacing_2"])
        self.assertEqual(package["update_boundary"]["function"], "draft_fn_00002100")
        self.assertEqual(symbols, {"draft_fn_00002000": "0x00002000", "draft_fn_00002100": "0x00002100"})

    def test_draft_self_calling_wait_function_refuses_the_package(self) -> None:
        words = _program({
            0x2000: [_i(0x09, _ZERO, _A0, 2), _jal(_STUB_MULTI), _NOP,
                     _jal(0x2000), _NOP, _JR_RA, _NOP],
        })
        draft = draft_timing_package(words, {_STUB_MULTI: _IMP_MULTI}, function_starts=[0x2000])
        # The only boundary candidate is the pacing function itself, so the draft
        # package fails validation: the boundary must not be a rewritten site.
        with self.assertRaises(EnhancementPackageError) as ctx:
            draft_package_declaration(draft, words, package_id="synth-60hz",
                                      title_id="synthetic-allegrex-v1",
                                      executable_sha256="a" * 64, game_version="1.00")
        self.assertEqual(str(ctx.exception), "update_boundary: update_boundary must not be a rewritten site")

    # -- ELF readers ----------------------------------------------------------

    def test_elf_readers_refuse_uninitialised_and_code_spans(self) -> None:
        # Allocated, writable, non-executable PROGBITS in one PT_LOAD: readable.
        elf = _stub_elf(section_flags=2)
        _words, read_data = elf_readers(elf)
        self.assertEqual(read_data(0x2000, 4), _RODATA_STOCK)
        # The same span named .text is a code span: read_data refuses it.
        elf_text = _stub_elf(section_flags=2, section_name=".text")
        self.assertIsNone(elf_readers(elf_text)[1](0x2000, 4))
        # A span no allocated section fully covers is not initialised data.
        elf_short = _stub_elf(section_flags=2)
        elf_short.sections[0]["size"] = 2
        self.assertIsNone(elf_readers(elf_short)[1](0x2000, 4))

    def test_elf_constant_reader_only_readonly_initialised_data(self) -> None:
        # flags: 2 = allocated. A read-only (.rodata-like) section is readable.
        read_const = elf_constant_reader(_stub_elf(section_flags=2))
        self.assertEqual(read_const(0x2000, 4), _RODATA_STOCK)
        self.assertIsNone(read_const(0x2004, 4))       # outside the section
        # Writable (flag 1 set) data can change at run time: not a constant.
        writable = elf_constant_reader(_stub_elf(section_flags=3))
        self.assertIsNone(writable(0x2000, 4))
        # Executable-flagged (flag 4 set) data is not a constant either.
        executable = elf_constant_reader(_stub_elf(section_flags=6))
        self.assertIsNone(executable(0x2000, 4))
        # A short underlying read stays None rather than a partial value.
        elf = _stub_elf(section_flags=2)
        del elf.mem[0x2003]
        self.assertIsNone(elf_constant_reader(elf)(0x2000, 4))

    def test_elf_constant_reader_refuses_a_span_that_runs_past_the_section_end(self) -> None:
        # The file image continues past the 4-byte section, so only the section bound refuses.
        elf = _stub_elf(section_flags=2)
        elf.mem.update({0x2004 + i: 0xAA for i in range(8)})
        read_const = elf_constant_reader(elf)
        self.assertEqual(read_const(0x2000, 4), _RODATA_STOCK)
        self.assertEqual(read_const(0x2002, 2), _RODATA_STOCK[2:])
        self.assertIsNone(read_const(0x2002, 4))       # ends two bytes past the section
        self.assertIsNone(read_const(0x2003, 2))       # starts inside, ends one byte past
        self.assertIsNone(read_const(0x2004, 4))       # starts at the section end

    def test_elf_file_backed_offset_bounds(self) -> None:
        elf = _stub_elf(section_flags=2)
        back = enhancement_package._elf_file_backed_offset
        self.assertEqual(back(elf, 0x2000, 4), 0x2000)
        self.assertEqual(back(elf, 0x20FE, 2), 0x2000 + 0xFE)
        self.assertIsNone(back(elf, 0x20FE, 4))        # past the file-backed end
        self.assertIsNone(back(elf, 0x2000, 0))        # empty span
        self.assertIsNone(back(elf, 0x2000, -4))       # negative span
        self.assertIsNone(back(elf, 0x3000, 4))        # no segment covers it

def _ar(rs: int, rt: int, rd: int, sa: int, fn: int) -> int:
    return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn

def _afpu_s(fn: int, ft: int, fs: int, fd: int) -> int:
    # add/sub/mul/... .s fd, fs, ft: op 0x11, fmt 0x10, ft, fs in rd field, fd in sa field.
    return (0x11 << 26) | (0x10 << 21) | (ft << 16) | (fs << 11) | (fd << 6) | fn

def _arefusal(test: unittest.TestCase, fn: Any, *args: Any, **kwargs: Any) -> str:
    with test.assertRaises(EnhancementPackageError) as ctx:
        fn(*args, **kwargs)
    return str(ctx.exception)

class TestPlannerGaps(unittest.TestCase):
    """Planner branches the older suite does not pin."""

    def _plan(self, transform: str, word: int, **extra: Any) -> dict[str, Any]:
        planned: dict[str, Any] = plan_site_rewrite(dict({"id": "S", "transform": transform}, **extra), word)
        return planned

    def test_lui_ori_value_refuses_a_lui_with_a_source_register_or_zero(self) -> None:
        # _lui_ori_value: the lui must be lui rt,hi with rs field 0 and rt != 0.
        site = {"id": "S", "transform": "count_x2"}
        message = _arefusal(self, enhancement_package._lui_ori_value, site,
                           _i(0x0F, 4, 2, 0x3F4C), _i(0x0D, 2, 2, 0xCCCD))
        self.assertEqual(message, "site S: transform 'count_x2' has no defined rewrite for "
                                  "instruction 0x3c823f4c (the float starts with lui) (fail-closed refusal)")
        message = _arefusal(self, enhancement_package._lui_ori_value, site,
                           _i(0x0F, 0, 0, 0x3F4C), _i(0x0D, 0, 0, 0xCCCD))
        self.assertIn("(the float starts with lui)", message)

    def test_float_pair_refuses_nonfinite_and_out_of_range_decay_values(self) -> None:
        # A lui/ori pair of inf refuses as not finite; 1.5 refuses in _scale_value.
        lui_inf, ori_zero = _i(0x0F, 0, 2, 0x7F80), _i(0x0D, 2, 2, 0)
        for transform in ("step_x0.5", "decay_k_to_1-sqrt(1-k)"):
            with self.subTest(transform=transform):
                message = _arefusal(self, plan_float_pair_rewrite,
                                   {"id": "S", "transform": transform}, lui_inf, ori_zero)
                self.assertEqual(message, f"site S: transform '{transform}' has no defined rewrite for "
                                          "instruction 0x3c027f80 (float constant inf is not finite) "
                                          "(fail-closed refusal)")
        message = _arefusal(self, plan_float_pair_rewrite,
                           {"id": "S", "transform": "decay_k_to_1-sqrt(1-k)"},
                           _i(0x0F, 0, 2, 0x3FC0), ori_zero)
        self.assertIn("(1.5 is outside (0, 1))", message)

    def test_launch_velocity_pair_refuses_without_finite_stock_acceleration(self) -> None:
        # Acceleration None or not finite refuses the pair planner.
        lui, ori = _i(0x0F, 0, 2, 0x3F80), _i(0x0D, 2, 2, 0)
        for acceleration in (None, float("inf"), float("nan")):
            with self.subTest(acceleration=acceleration):
                message = _arefusal(self, plan_float_pair_rewrite,
                                   {"id": "S", "transform": "launch_velocity_x0.5"},
                                   lui, ori, acceleration=acceleration)
                self.assertIn("(launch_velocity_x0.5 needs the stock acceleration)", message)

    def test_two_update_factors_refuse_damping_and_step_outside_the_model(self) -> None:
        # C*L must lie in (0, 1) and the step must be positive and finite.
        for damping, step in ((1.0, 0.1), (1.5, 0.1), (0.0, 0.1), (0.5, 0.0), (0.5, -0.1)):
            with self.subTest(damping=damping, step=step):
                with self.assertRaises(ValueError):
                    enhancement_package.two_update_factors(damping, 1.0, step)
        with self.assertRaisesRegex(ValueError, r"c\*L = 1\.5, is outside \(0, 1\)"):
            enhancement_package.two_update_factors(1.5, 1.0, 0.1)
        with self.assertRaisesRegex(ValueError, r"the stock step h = 0\.0 is not a positive number"):
            enhancement_package.two_update_factors(0.5, 1.0, 0.0)
        with self.assertRaisesRegex(ValueError, r"the stock step h = inf is not a positive number"):
            enhancement_package.two_update_factors(0.5, 1.0, float("inf"))

    def test_f64_high_refuses_non_power_transform_and_abnormal_doubles(self) -> None:
        # F64_high needs a power-of-two transform and a normal double exponent.
        message = _arefusal(self, self._plan, "decay_k_to_1-sqrt(1-k)", _i(0x0F, 0, 4, 0x4011),
                           operand="f64_high")
        self.assertIn("(f64_high takes the lui of a double and a power-of-two scale)", message)
        for transform, word in (("count_x2", _i(0x0F, 0, 4, 0x0000)),
                                ("count_x2", _i(0x0F, 0, 4, 0x7FF1)),
                                ("step_x0.5", _i(0x0F, 0, 4, 0x7FF1)),
                                ("step_x0.5", _i(0x0F, 0, 4, 0x0011))):
            with self.subTest(transform=transform, word=f"{word:08x}"):
                message = _arefusal(self, self._plan, transform, word, operand="f64_high")
                self.assertIn("(lui value is not a normal double's upper word)", message)

    def test_accel_x025_refuses_non_lui_and_abnormal_exponents(self) -> None:
        # A lone lui only, exponent in [3, 254].
        message = _arefusal(self, self._plan, "accel_x0.25", _i(0x09, 0, 4, 2))
        self.assertIn("(accel_x0.25 takes the lui of a float (or a lui/ori pair))", message)
        for imm in (0x0100, 0x7F80):  # exponent 2 and 255
            with self.subTest(imm=hex(imm)):
                message = _arefusal(self, self._plan, "accel_x0.25", _i(0x0F, 0, 2, imm))
                self.assertIn("(lui value is not a normal float constant)", message)
        self.assertEqual(self._plan("accel_x0.25", _i(0x0F, 0, 2, 0x0180))["kind"], "word")

    def test_launch_velocity_single_word_refuses_in_the_word_planner(self) -> None:
        # Launch_velocity_x0.5 has no single-word rewrite.
        message = _arefusal(self, self._plan, "launch_velocity_x0.5", _i(0x0F, 0, 4, 0x3F80))
        self.assertEqual(message, "site S: transform 'launch_velocity_x0.5' has no defined rewrite for "
                                  "instruction 0x3c043f80 (launch_velocity_x0.5 rewrites a lui/ori float "
                                  "pair) (fail-closed refusal)")

    def test_clip_x_widen_refuses_a_non_call_word_in_the_planner(self) -> None:
        # The planner itself refuses a non-jal word, before any codegen text exists.
        message = _arefusal(self, self._plan, "clip_x_widen", _i(0x09, 0, 4, 2),
                           clip_register="v0", clip_offsets=[640])
        self.assertIn("(clip_x_widen takes a jal: it acts after the call returns)", message)
        jal = (0x03 << 26) | 0x120
        self.assertEqual(self._plan("clip_x_widen", jal, clip_register="v0", clip_offsets=[640, 448]),
                         {"kind": "clip_x_widen", "reg": 2, "offsets": [640, 448]})

    def test_value_reference_refuses_a_bare_lui_without_its_low_word(self) -> None:
        # A lui pins a float only with low_insn_offset present.
        message = _arefusal(self, self._plan, "value_reference", _i(0x0F, 0, 4, 0x3F80))
        self.assertIn("(value_reference pins the float an lwc1 or lv.s loads, or a lui/ori pair builds)",
                      message)
        self.assertEqual(self._plan("value_reference", _i(0x0F, 0, 4, 0x3F80), low_insn_offset=4),
                         {"kind": "reference"})

    def test_gate_30hz_plans_jalr_and_accumulating_forms_and_refuses_the_rest(self) -> None:
        # Jalr, r-type and fpu accumulating updates gate; other forms refuse.
        self.assertEqual(self._plan("gate_30hz", _ar(25, 0, 31, 0, 0x09)), {"kind": "gate"})   # jalr ra, t9
        self.assertEqual(self._plan("gate_30hz", _ar(4, 5, 4, 0, 0x21)), {"kind": "gate"})     # addu a0, a0, a1
        self.assertEqual(self._plan("gate_30hz", _afpu_s(0x00, 4, 2, 2)), {"kind": "gate"})    # add.s f2, f2, f4
        self.assertEqual(self._plan("gate_30hz", _afpu_s(0x00, 4, 2, 4)), {"kind": "gate"})    # add.s f4, f2, f4
        self.assertEqual(self._plan("gate_30hz", _afpu_s(0x01, 4, 2, 4)), {"kind": "gate"})    # sub.s f4, f2, f4
        for word in (_ar(4, 5, 6, 0, 0x21), _ar(0, 0, 0, 0, 0x21), _afpu_s(0x00, 4, 6, 2),
                     _afpu_s(0x00, 2, 6, 4)):
            with self.subTest(word=f"{word:08x}"):
                message = _arefusal(self, self._plan, "gate_30hz", word)
                self.assertIn("(gate_30hz needs a call or an accumulating update)", message)

    def test_unknown_transform_is_named_by_the_planner(self) -> None:
        # An unknown transform refuses by name, not with the generic class refusal.
        message = _arefusal(self, self._plan, "nope_x9", _i(0x09, 0, 4, 2))
        self.assertEqual(message, "Unknown transform 'nope_x9' at site S")

    def test_accumulating_immediate_halves_to_a_word_only_when_exact(self) -> None:
        # An even accumulating step halves as a word; an odd one refuses.
        self.assertEqual(self._plan("step_x0.5", _i(0x09, 4, 4, 4)),
                         {"kind": "word", "word": _i(0x09, 4, 4, 2)})
        self.assertEqual(self._plan("step_x0.5", _i(0x09, 4, 4, -4)),
                         {"kind": "word", "word": _i(0x09, 4, 4, -2)})
        message = _arefusal(self, self._plan, "step_x0.5", _i(0x09, 4, 4, 3))
        self.assertIn("(accumulating immediate without an exact rescale)", message)
        message = _arefusal(self, self._plan, "count_x2", _i(0x09, 4, 4, 4))
        self.assertIn("(accumulating immediate without an exact rescale)", message)

    def test_immediate_rescale_must_be_exact_and_in_range(self) -> None:
        # No exact rescale, or a doubled immediate past 16 bits, refuses by value.
        message = _arefusal(self, self._plan, "probability_per_update_x0.5", _i(0x09, 0, 4, 3))
        self.assertIn("(immediate 3 has no exact x0.5 rescale)", message)
        message = _arefusal(self, self._plan, "count_x2", _i(0x09, 0, 4, 0x4000))
        self.assertIn("(immediate 16384 has no exact x2 rescale)", message)
        self.assertEqual(self._plan("step_x0.5", _i(0x0A, 4, 5, 100))["word"], _i(0x0A, 4, 5, 50))

    def test_andi_period_mask_rescales_only_as_2_to_the_n_minus_1(self) -> None:
        # Mask form and rescaled range.
        self.assertEqual(self._plan("count_x2", _i(0x0C, 4, 5, 7))["word"], _i(0x0C, 4, 5, 15))
        self.assertEqual(self._plan("step_x0.5", _i(0x0C, 4, 5, 3))["word"], _i(0x0C, 4, 5, 1))
        message = _arefusal(self, self._plan, "count_x2", _i(0x0C, 4, 5, 6))
        self.assertIn("(andi mask is not 2^n - 1)", message)
        message = _arefusal(self, self._plan, "count_x2", _i(0x0C, 4, 5, 0xFFFF))
        self.assertIn("(andi mask has no exact rescale)", message)
        message = _arefusal(self, self._plan, "step_x0.5", _i(0x0C, 4, 5, 1))
        self.assertIn("(andi mask has no exact rescale)", message)

    def test_sll_shift_rescales_only_within_range(self) -> None:
        # Shift count moves by one; 0 halved and 31 doubled refuse. The nop refuses as a class.
        self.assertEqual(self._plan("count_x2", _ar(0, 4, 4, 5, 0x00))["word"], _ar(0, 4, 4, 6, 0x00))
        for transform, word in (("count_x2", _ar(0, 4, 4, 31, 0x00)),
                                ("step_x0.5", _ar(0, 4, 4, 0, 0x00))):
            with self.subTest(transform=transform, word=f"{word:08x}"):
                message = _arefusal(self, self._plan, transform, word)
                self.assertIn("(sll shift has no exact rescale)", message)
        message = _arefusal(self, self._plan, "count_x2", 0)
        self.assertIn("(instruction class has no defined rescale)", message)

    def test_addu_subu_accumulator_gates_only_at_half_rate(self) -> None:
        # Accumulating addu/subu gates under a halved transform only.
        self.assertEqual(self._plan("step_x0.5", _ar(4, 5, 4, 0, 0x21)), {"kind": "gate"})
        message = _arefusal(self, self._plan, "step_x0.5", _ar(4, 5, 6, 0, 0x23))
        self.assertIn("(instruction class has no defined rescale)", message)
        message = _arefusal(self, self._plan, "count_x2", _ar(4, 5, 4, 0, 0x21))
        self.assertIn("(instruction class has no defined rescale)", message)

    def test_integer_load_to_zero_refuses_and_halved_load_refuses(self) -> None:
        # Lw into $zero has no scale_int_reg; a halved integer load has no rewrite.
        message = _arefusal(self, self._plan, "count_x2", _i(0x23, 4, 0, 0))
        self.assertIn("(instruction class has no defined rescale)", message)
        self.assertEqual(self._plan("count_x2", _i(0x23, 4, 5, 0)), {"kind": "scale_int_reg", "reg": 5})
        message = _arefusal(self, self._plan, "step_x0.5", _i(0x23, 4, 5, 0))
        self.assertIn("(instruction class has no defined rescale)", message)

    def test_cvt_s_w_scales_its_result_register(self) -> None:
        # Cvt.s.w fd, fs scales fd (the sa field), for both factors.
        word = (0x11 << 26) | (0x14 << 21) | (4 << 11) | (2 << 6) | 0x20
        self.assertEqual(self._plan("step_x0.5", word), {"kind": "scale_f_reg", "reg": 2, "factor": 0.5})
        self.assertEqual(self._plan("count_x2", word), {"kind": "scale_f_reg", "reg": 2, "factor": 2.0})

def _move2(d: int, s: int) -> int:
    return (s << 21) | (d << 11) | 0x21

def _rd2(words: dict[int, int]) -> Any:
    return lambda a, n: ([words[a + 4 * i] for i in range(n)]
                        if all(a + 4 * i in words for i in range(n)) else None)

class TestResolverGaps(unittest.TestCase):
    """Build-side resolver refusals not pinned by tools/test_enhancement_package.py."""

    JR = 0x03E00008
    NOP = 0
    ADD = 0x2404001E  # addiu a0, zero, 30

    def _pkg(self, sites: list[dict[str, Any]], **extra: Any) -> dict[str, Any]:
        pkg: dict[str, Any] = {
            "schema_version": 1, "id": "synth.resolver", "display_name": "Synthetic resolver",
            "version": "1.0.0", "category": "timing_frame_presentation",
            "target_title_id": "synthetic-allegrex-v1", "game_version": "1.00",
            "executable_sha256": "a" * 64, "capabilities": ["gate_30hz", "count_x2"],
            "rng_policy": {"mode": "subtick_30hz", "reason": "No random rolls in this fixture."},
            "sites": sites,
        }
        pkg.update(extra)
        return pkg

    def _site(self, **kw: Any) -> dict[str, Any]:
        site: dict[str, Any] = {"id": "S1", "function": "synth_f", "insn_offset": 0,
                                "stock_digest": enhancement_package.compute_stock_words_digest([self.ADD]),
                                "transform": "count_x2"}
        site.update(kw)
        return site

    def _words(self) -> dict[int, int]:
        return {0x1000: self.ADD, 0x1004: self.JR, 0x1008: self.NOP}

    def _resolve(self, pkg: dict[str, Any], **kw: Any) -> Any:
        kw.setdefault("executable_sha256", "a" * 64)
        kw.setdefault("symbol_to_addr", {"synth_f": 0x1000})
        kw.setdefault("read_words_fn", _rd2(self._words()))
        return enhancement_package.verify_and_resolve_sites(pkg, **kw)

    # --- _read_verified_words and _resolve_function_address, through the sites path ---

    def test_executable_digest_mismatch_refuses_the_resolver_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^executable_sha256: Executable SHA-256 mismatch \(fail-closed refusal\): package expects "
                + "a" * 64 + ", executable has " + "b" * 64 + r"\Z"):
            self._resolve(self._pkg([self._site()]), executable_sha256="B" * 64)

    def test_a_resolved_address_that_is_no_known_function_entry_is_refused(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(S1\)\.function: Resolved address 0x00001002 for 'synth_f' is not a known "
                r"function entry \(fail-closed refusal\)\Z"):
            self._resolve(self._pkg([self._site()]), symbol_to_addr={"synth_f": 0x1002},
                          known_functions=[0x1000])

    def test_unreadable_site_words_are_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(S1\)\.stock_digest: Cannot read 1 instruction word\(s\) at synth_f\+0 "
                r"\(fail-closed refusal\)\Z"):
            self._resolve(self._pkg([self._site()]), read_words_fn=_rd2({}))

    def test_stock_word_digest_mismatch_is_refused_by_name(self) -> None:
        got = enhancement_package.compute_stock_words_digest([self.ADD])
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(S1\)\.stock_digest: Stock instruction digest mismatch at synth_f\+0 "
                r"\(fail-closed refusal\): expected " + "0" * 64 + ", got " + got + r"\Z"):
            self._resolve(self._pkg([self._site(stock_digest="0" * 64)]))

    def test_an_unresolvable_function_symbol_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(S1\)\.function: Cannot resolve symbolic function 'synth_f' in guest "
                r"executable \(fail-closed refusal\)\Z"):
            self._resolve(self._pkg([self._site()]), symbol_to_addr={})

    def test_an_ambiguous_fallback_function_is_refused_by_name(self) -> None:
        words = {0x1000: self.ADD, 0x1004: self.JR, 0x2000: self.ADD, 0x2004: self.JR}
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(S1\)\.function: Ambiguous symbolic function 'synth_f' without symbol map: "
                r"matched 2 candidate functions \(fail-closed refusal\)\Z"):
            self._resolve(self._pkg([self._site()]), symbol_to_addr={}, read_words_fn=_rd2(words),
                          known_functions=[0x1000, 0x2000])

    def test_two_sites_resolving_to_one_address_are_refused(self) -> None:
        sites = [self._site(), self._site(id="S2", function="synth_g")]
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[1\]\(S2\): Duplicate resolved instruction address 0x00001000 "
                r"\(fail-closed refusal\)\Z"):
            self._resolve(self._pkg(sites), symbol_to_addr={"synth_f": 0x1000, "synth_g": 0x1000})

    def test_stock_values_on_a_float_pair_site_are_refused_by_the_resolver(self) -> None:
        lui, ori = 0x3C023F80, 0x34423F80
        words = {0x1000: lui, 0x1004: ori, 0x1008: self.JR, 0x100C: self.NOP}
        site = {"id": "P1", "function": "synth_f", "insn_offset": 0, "word_count": 2,
                "stock_digest": enhancement_package.compute_stock_words_digest([lui, ori]),
                "transform": "count_x2", "stock_values": [1.0]}
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(P1\)\.stock_values: stock_values belongs only to swc1 and sw store sites\Z"):
            self._resolve(self._pkg([site]), read_words_fn=_rd2(words))

    def test_a_gate_without_an_update_boundary_is_refused_by_the_resolver(self) -> None:
        # A unit step under step_x0.5 plans a gate but is not a gate transform, so validation
        # lets it through and the resolver's own check refuses it.
        words = {0x1000: _i(0x09, 5, 5, 1), 0x1004: self.JR, 0x1008: self.NOP}
        site = {"id": "G1", "function": "synth_f", "insn_offset": 0,
                "stock_digest": enhancement_package.compute_stock_words_digest([_i(0x09, 5, 5, 1)]),
                "transform": "step_x0.5"}
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^update_boundary: Sites \['G1'\] run on alternate logic updates, but the package declares no "
                r"update_boundary to count them \(fail-closed refusal\)\Z"):
            self._resolve(self._pkg([site]), read_words_fn=_rd2(words))

    # --- update_boundary resolver ---

    def _boundary_pkg(self, **bnd_kw: Any) -> dict[str, Any]:
        bnd: dict[str, Any] = {"function": "synth_f", "insn_offset": 4,
                               "stock_digest": enhancement_package.compute_stock_words_digest([self.JR])}
        bnd.update(bnd_kw)
        return self._pkg([self._site()], update_boundary=bnd)

    def test_boundary_digest_mismatch_is_refused_by_name(self) -> None:
        got = enhancement_package.compute_stock_words_digest([self.JR])
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^update_boundary\.stock_digest: Stock instruction digest mismatch at synth_f\+4 "
                r"\(fail-closed refusal\): expected " + "0" * 64 + ", got " + got + r"\Z"):
            enhancement_package.verify_and_resolve_update_boundary(
                self._boundary_pkg(stock_digest="0" * 64), symbol_to_addr={"synth_f": 0x1000},
                read_words_fn=_rd2(self._words()))

    def test_an_unresolvable_boundary_function_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^update_boundary\.function: Cannot resolve symbolic function 'synth_f' in guest "
                r"executable \(fail-closed refusal\)\Z"):
            enhancement_package.verify_and_resolve_update_boundary(
                self._boundary_pkg(), symbol_to_addr={}, read_words_fn=_rd2(self._words()))

    def test_unreadable_boundary_word_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^update_boundary\.stock_digest: Cannot read 1 instruction word\(s\) at synth_f\+4 "
                r"\(fail-closed refusal\)\Z"):
            enhancement_package.verify_and_resolve_update_boundary(
                self._boundary_pkg(), symbol_to_addr={"synth_f": 0x1000}, read_words_fn=_rd2({}))

    # --- ace_parts resolver ---

    def _ace_pkg(self, sites: list[dict[str, Any]]) -> dict[str, Any]:
        pkg = self._pkg(
            [{"id": "SYNTH_COUNT", "function": "synth_callee", "insn_offset": 0,
              "stock_digest": enhancement_package.compute_stock_words_digest([0x24020001]),
              "transform": "count_x2"}],
            update_boundary={"function": "synth_callee", "insn_offset": 8,
                             "stock_digest": enhancement_package.compute_stock_words_digest([self.JR])})
        pkg["ace_parts"] = {"load": {"sites": sites}}
        return pkg

    def _ace_site(self, **kw: Any) -> dict[str, Any]:
        site: dict[str, Any] = {"id": "A1", "function": "synth_loader", "insn_offset": 0,
                                "stock_digest": enhancement_package.compute_stock_words_digest([_jal(0x2000)]),
                                "transform": "vblank_wait_skip"}
        site.update(kw)
        return site

    def _ace_words(self) -> dict[int, int]:
        return {0x1000: _jal(0x2000), 0x1004: self.NOP, 0x2000: 0x24020001, 0x2004: self.JR, 0x2008: self.NOP}

    def _ace_resolve(self, pkg: dict[str, Any], **kw: Any) -> Any:
        kw.setdefault("symbol_to_addr", {"synth_loader": 0x1000, "synth_callee": 0x2000})
        kw.setdefault("read_words_fn", _rd2(self._ace_words()))
        return enhancement_package.verify_and_resolve_ace_parts(pkg, **kw)

    def test_two_ace_parts_on_one_address_are_refused(self) -> None:
        sites = [self._ace_site(), self._ace_site(id="A2", function="synth_loader_alias")]
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^ace_parts\.load\.sites\[1\]\(A2\): Duplicate resolved instruction address 0x00001000 "
                r"\(fail-closed refusal\)\Z"):
            self._ace_resolve(self._ace_pkg(sites),
                              symbol_to_addr={"synth_loader": 0x1000, "synth_loader_alias": 0x1000,
                                               "synth_callee": 0x2000})

    def test_an_unresolvable_ace_part_function_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^ace_parts\.load\.sites\[0\]\(A1\)\.function: Cannot resolve symbolic function "
                r"'synth_loader' in guest executable \(fail-closed refusal\)\Z"):
            self._ace_resolve(self._ace_pkg([self._ace_site()]), symbol_to_addr={"synth_callee": 0x2000})

    def test_unreadable_ace_part_word_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^ace_parts\.load\.sites\[0\]\(A1\)\.stock_digest: Cannot read 1 instruction word\(s\) "
                r"at synth_loader\+0 \(fail-closed refusal\)\Z"):
            self._ace_resolve(self._ace_pkg([self._ace_site()]), read_words_fn=_rd2({}))

    def test_ace_part_digest_mismatch_is_refused_by_name(self) -> None:
        got = enhancement_package.compute_stock_words_digest([_jal(0x2000)])
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^ace_parts\.load\.sites\[0\]\(A1\)\.stock_digest: Stock instruction digest mismatch "
                r"at synth_loader\+0 \(fail-closed refusal\): expected " + "0" * 64 + ", got " + got + r"\Z"):
            self._ace_resolve(self._ace_pkg([self._ace_site(stock_digest="0" * 64)]))

    # --- alternate resolution (_resolve_alternates) ---

    def _alt_pkg(self, target: dict[int, int], alternates: list[str]) -> tuple[dict[str, Any], dict[int, int]]:
        words: dict[int, int] = {0x1000: _jal(0x2000), 0x1004: self.NOP, 0x1008: self.JR, 0x100C: self.NOP,
                                 0x4000: self.JR, 0x4004: self.NOP, 0x4100: self.JR, 0x4104: self.NOP}
        words.update(target)
        site = {"id": "ALT", "function": "synth_caller", "insn_offset": 0,
                "stock_digest": enhancement_package.compute_stock_words_digest([_jal(0x2000)]),
                "transform": "gate_30hz_alt", "alternates": alternates}
        boundary_digest = enhancement_package.compute_stock_words_digest([self.JR])
        pkg = self._pkg([site], update_boundary={"function": "synth_caller", "insn_offset": 8,
                                                  "stock_digest": boundary_digest})
        return pkg, words

    def _alt_resolve(self, pkg: dict[str, Any], words: dict[int, int], symbols: dict[str, int]) -> Any:
        return enhancement_package.verify_and_resolve_sites(
            pkg, executable_sha256="a" * 64, symbol_to_addr=symbols, read_words_fn=_rd2(words),
            known_functions=[0x1000, 0x2000, 0x4000, 0x4100])

    def test_two_alternates_naming_one_function_are_refused(self) -> None:
        target = {0x2000: _move2(17, 4), 0x2004: _jal(0x4000), 0x2008: self.NOP,
                  0x200C: _move2(4, 17), 0x2010: _jal(0x4100), 0x2014: self.NOP, 0x2018: self.JR, 0x201C: self.NOP}
        pkg, words = self._alt_pkg(target, ["synth_tick1", "synth_tick1_alias"])
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(ALT\)\.alternates: two alternates name the same function "
                r"\(fail-closed refusal\)\Z"):
            self._alt_resolve(pkg, words, {"synth_caller": 0x1000, "synth_tick1": 0x4000,
                                           "synth_tick1_alias": 0x4000, "synth_tick2": 0x4100})

    def test_an_alternate_called_twice_on_one_path_is_refused(self) -> None:
        # bne v0, zero back to the tick1 call: a returning path may call it twice.
        target = {0x2000: _move2(17, 4), 0x2004: _jal(0x4000), 0x2008: self.NOP,
                  0x200C: _i(0x05, 2, 0, (0x2004 - 0x200C - 4) // 4), 0x2010: self.NOP,
                  0x2014: _move2(4, 17), 0x2018: _jal(0x4100), 0x201C: self.NOP, 0x2020: self.JR, 0x2024: self.NOP}
        pkg, words = self._alt_pkg(target, ["synth_tick1", "synth_tick2"])
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^sites\[0\]\(ALT\): gate_30hz_alt target 0x00002000 can call alternate 0x00004000 more than "
                r"once on a path that returns \(fail-closed refusal\)\Z"):
            self._alt_resolve(pkg, words, {"synth_caller": 0x1000, "synth_tick1": 0x4000, "synth_tick2": 0x4100})

    # --- data sites resolver ---

    def _data_pkg(self, data_sites: list[dict[str, Any]]) -> dict[str, Any]:
        return self._pkg([self._site()], data_sites=data_sites)

    def _dsite(self, **kw: Any) -> dict[str, Any]:
        site: dict[str, Any] = {"id": "D1", "symbol": "synth_table", "offset": 0, "type": "s32", "count": 1,
                                "stock_digest": hashlib.sha256(struct.pack("<i", 30)).hexdigest(),
                                "transform": "count_x2"}
        site.update(kw)
        return site

    def _data_resolve(self, pkg: dict[str, Any], **kw: Any) -> Any:
        kw.setdefault("symbol_to_addr", {"synth_table": 0x2000})
        kw.setdefault("read_data_fn", lambda a, n: {0x2000: struct.pack("<i", 30)}.get(a))
        return enhancement_package.verify_and_resolve_data_sites(pkg, **kw)

    def test_unreadable_data_site_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^data_sites\[0\]\(D1\): synth_table\+0 is not 4 bytes of initialised data "
                r"\(fail-closed refusal\)\Z"):
            self._data_resolve(self._data_pkg([self._dsite()]), read_data_fn=lambda a, n: None)

    def test_a_short_data_site_read_is_refused_by_name(self) -> None:
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^data_sites\[0\]\(D1\): synth_table\+0 is not 8 bytes of initialised data "
                r"\(fail-closed refusal\)\Z"):
            self._data_resolve(self._data_pkg([self._dsite(count=2)]))

    def test_data_site_digest_mismatch_is_refused_by_name(self) -> None:
        got = hashlib.sha256(struct.pack("<i", 30)).hexdigest()
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^data_sites\[0\]\(D1\)\.stock_digest: Stock data digest mismatch at synth_table\+0 "
                r"\(fail-closed refusal\): expected " + "0" * 64 + ", got " + got + r"\Z"):
            self._data_resolve(self._data_pkg([self._dsite(stock_digest="0" * 64)]))

    def test_an_unrescalable_data_element_is_refused_by_name(self) -> None:
        site = self._dsite(type="f32", transform="decay_k_to_1-sqrt(1-k)",
                           stock_digest=hashlib.sha256(struct.pack("<f", 30.0)).hexdigest())
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^data_sites\[0\]\(D1\): element 0: 30\.0 is outside \(0, 1\) \(fail-closed refusal\)\Z"):
            self._data_resolve(self._data_pkg([site]),
                               read_data_fn=lambda a, n: struct.pack("<f", 30.0))

    def test_overlapping_data_sites_are_refused_at_resolve_time(self) -> None:
        sites = [self._dsite(), self._dsite(id="D2", symbol="synth_other")]
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"^data_sites: data sites D1 and D2 overlap \(fail-closed refusal\)\Z"):
            self._data_resolve(self._data_pkg(sites),
                               symbol_to_addr={"synth_table": 0x2000, "synth_other": 0x2000})

    # --- referenced floats (_loaded_float_address / _refuse_second_path) ---

    def _ref_pkg(self, world: list[int], ref_offset: int) -> tuple[dict[str, Any], dict[int, int], bytes]:
        """A velocity_source_x_kappa site whose kappa comes from a referenced lwc1 (site X).

        WORLD at 0x1000 holds ``world``; the load under test is its lwc1. DAMP/DSTEP are
        lui/ori pairs at synth_refs 0x3000. Data words (damping 0.25, step 0.0625) live at 0x2000.
        """
        def pair(bits: int) -> tuple[int, int]:
            return (0x3C02 << 16) | ((bits >> 16) & 0xFFFF), (0x34420000) | (bits & 0xFFFF)
        words: dict[int, int] = {0x1000 + 4 * i: w for i, w in enumerate(world)}
        refs = []
        for k, (rid, val) in enumerate((("DAMP", 0.25), ("DSTEP", 0.0625))):
            bits = struct.unpack("<I", struct.pack("<f", val))[0]
            a, b = pair(bits)
            words[0x3000 + 8 * k] = a
            words[0x3000 + 8 * k + 4] = b
            refs.append({"id": rid, "function": "synth_refs", "insn_offset": 8 * k, "word_count": 2,
                         "stock_digest": enhancement_package.compute_stock_words_digest([a, b]),
                         "transform": "value_reference"})
        data = struct.pack("<2f", 0.25, 0.0625) + b"\x00" * 0x50
        x_site = {"id": "X", "function": "synth_world", "insn_offset": ref_offset,
                  "stock_digest": enhancement_package.compute_stock_words_digest([world[ref_offset // 4]]),
                  "transform": "value_reference"}
        boost = {"id": "BOOST", "function": "synth_tune", "insn_offset": 0,
                 "stock_digest": enhancement_package.compute_stock_words_digest([_i(0x31, 4, 12, 0)]),
                 "transform": "velocity_source_x_kappa", "damping_site": "X", "damping_step_site": "DSTEP"}
        words[0x1100] = _i(0x31, 4, 12, 0)  # lwc1 f12, 0(a0)
        words[0x1104] = self.JR
        words[0x1108] = self.NOP
        pkg = self._pkg([x_site, boost] + refs)
        pkg["capabilities"] = ["two_update_motion"]
        return pkg, words, data

    def _ref_resolve(self, pkg: dict[str, Any], words: dict[int, int], data: bytes) -> Any:
        def read_const(addr: int, count: int) -> bytes | None:
            if addr - 0x2000 < 0 or addr - 0x2000 + count > len(data):
                return None
            return data[addr - 0x2000:addr - 0x2000 + count]
        return enhancement_package.verify_and_resolve_sites(
            pkg, executable_sha256="a" * 64,
            symbol_to_addr={"synth_world": 0x1000, "synth_tune": 0x1100, "synth_refs": 0x3000},
            read_words_fn=_rd2(words), read_const_fn=read_const,
            known_functions=[0x1000, 0x1100, 0x3000])

    def test_a_reference_whose_base_write_cannot_be_told_is_refused(self) -> None:
        lui = _i(0x0F, 0, 2, 0)
        lwc1 = _i(0x31, 2, 12, 0x40)
        unknown = 0x78000000  # a word _gpr_destination cannot read (dest -1)
        world = [lui, unknown, lwc1, self.JR, self.NOP]
        pkg, words, data = self._ref_pkg(world, 8)
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"site 'X': cannot tell whether 0x78000000 at 0x00001004 writes the base register "
                r"of its load \(fail-closed refusal\)"):
            self._ref_resolve(pkg, words, data)

    def test_a_reference_with_a_reserved_branch_before_its_lui_is_refused(self) -> None:
        lui = _i(0x0F, 0, 2, 0)
        lwc1 = _i(0x31, 2, 12, 0x40)
        reserved = _i(0x06, 1, 3, 2)  # blez v1, +2: reserved encoding (rt != 0)
        # The reserved word sits two words before the lui, so the lui is not in its delay
        # slot and the lui is found; the scan of the code before the load then reads the
        # reserved word and refuses by name.
        world = [reserved, self.NOP, lui, lwc1, self.JR, self.NOP]
        pkg, words, data = self._ref_pkg(world, 12)
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"site 'X': reserved branch encoding at 0x00001000 \(fail-closed refusal\)"):
            self._ref_resolve(pkg, words, data)

    def test_a_reference_whose_lui_is_a_reserved_branch_slot_has_no_constant_address(self) -> None:
        lui = _i(0x0F, 0, 2, 0)
        lwc1 = _i(0x31, 2, 12, 0x40)
        reserved = _i(0x06, 1, 3, 2)  # blez v1, +2: reserved encoding (rt != 0)
        # The lui sits in the reserved word's delay slot, so the backward scan stops there
        # and the refusal is the constant-address one.
        world = [reserved, lui, lwc1, self.JR, self.NOP]
        pkg, words, data = self._ref_pkg(world, 8)
        with self.assertRaisesRegex(
                enhancement_package.EnhancementPackageError,
                r"site 'X' does not load from a constant address: no lui of its base register in the "
                r"straight-line code before it \(fail-closed refusal\)"):
            self._ref_resolve(pkg, words, data)

class TestWordCountThreeBuildRefusal4218(unittest.TestCase):
    """Pin both the early refusal and the resolver's independent check."""

    def test_build_refuses_word_count_3_issue_4218(self) -> None:
        # The digest matches all three synthetic addiu words.
        words = {0x1000: 0x24020002, 0x1004: 0x24020002, 0x1008: 0x24020002}
        digest = compute_stock_words_digest([words[0x1000], words[0x1004], words[0x1008]])
        pkg: dict[str, Any] = {
            "schema_version": 1, "id": "synth.wordcount", "display_name": "Synthetic word count",
            "version": "1.0.0", "category": "timing_frame_presentation",
            "target_title_id": "synthetic-allegrex-v1", "game_version": "1.00",
            "executable_sha256": "a" * 64, "capabilities": ["count_x2"],
            "rng_policy": {"mode": "subtick_30hz", "reason": "No random rolls in this fixture."},
            "sites": [{"id": "W3", "function": "f", "insn_offset": 0, "word_count": 3,
                       "stock_digest": digest, "transform": "count_x2"}],
        }

        def read_words(addr: int, count: int) -> list[int] | None:
            if addr not in words:
                return None
            return [words[addr + 4 * i] for i in range(count)]

        reader = mock.Mock(wraps=read_words)
        with self.assertRaises(EnhancementPackageError) as ctx:
            verify_and_resolve_sites(pkg, executable_sha256="a" * 64, symbol_to_addr={"f": 0x1000},
                                     read_words_fn=reader)
        reader.assert_not_called()
        self.assertIn("sites[0].word_count", str(ctx.exception))
        self.assertIn("Only one-word sites and lui/ori float pairs have a defined rewrite", str(ctx.exception))

        # Let the invalid declaration reach the resolver as if validation had missed it.
        with mock.patch.object(enhancement_package, "validate_package", return_value=pkg):
            with self.assertRaises(EnhancementPackageError) as ctx:
                verify_and_resolve_sites(pkg, executable_sha256="a" * 64, symbol_to_addr={"f": 0x1000},
                                         read_words_fn=reader)
        reader.assert_called_once_with(0x1000, 3)
        self.assertIn("sites[0](W3).word_count", str(ctx.exception))
        self.assertIn("Only one-word sites and lui/ori float pairs have a defined rewrite", str(ctx.exception))

if __name__ == "__main__":
    unittest.main()
