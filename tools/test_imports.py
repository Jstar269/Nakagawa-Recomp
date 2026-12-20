# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the trusted code-generation import-map compatibility path.

The strict audit parser in :mod:`psp_import_table` pairs stub slots through the
same layout model, so AuditAnalyzerParityTests checks it against the layouts
below.  ``tools/imports.py`` has to consume the retail
layouts the PSP loader accepts: named NID sections with unreferenced words
before or after the window-paired run, per-library stub sections, windows
detached from the named sections, and section-less inputs whose SceModuleInfo
only the first loadable segment's p_paddr locates. These tests keep each
compatibility bounded, visible in diagnostics, and failing closed for the
malformed variants.
"""

from __future__ import annotations

import contextlib
import io
import os
from pathlib import Path
import sys
import struct
import tempfile
import unittest
import unittest.mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import analyze
from analyze import Elf
import imports
import psp_import_table
from import_fixtures import (
    BASE_VADDR,
    DATA_FILE_OFF,
    INTERLEAVED_NIDS,
    INTERLEAVED_SHAPE,
    SYSLIB_EXPORT,
    build_import_elf,
    build_import_layout_elf,
    build_interleaved_import_elf,
    build_module_elf,
    build_stripped_module_elf,
)
import import_audit_gate

PRIMARY = [
    ("SynthAlpha", [0x22000001, 0x22000002, 0x22000003]),
    ("SynthBeta", [0x22000004]),
    ("SynthGamma", [0x22000005, 0x22000006]),
]
DETACHED = [
    ("SynthModuleOne", [0x33000001, 0x33000002]),
    ("SynthModuleTwo", [0x33000003]),
]


def _entry_offset(blob: bytes, index: int) -> int:
    """File offset of PspLibStubEntry ``index`` in a base-0 fixture."""
    elf = Elf(blob, base=0)
    header = elf.read_at_vaddr(elf.sec(".rodata.sceModuleInfo")["addr"], 52)
    libstub = struct.unpack_from("<I", header, 44)[0]
    returned: int = DATA_FILE_OFF + (libstub - BASE_VADDR) + 20 * index
    return returned


def _own_stub_run_layout(primary, moved: int):
    """A layout whose window ``moved`` has its own stub run, NIDs left in place.

    The shape of a stripped retail module importing from a game-supplied library:
    no .sceStub.text section, the system-library stubs in one block, the game
    library's stub run placed elsewhere by the linker (here past the NID table,
    leaving a gap after the stub block), and every NID contiguous in
    .rodata.sceNid. Returns (ELF bytes, expected stub map).
    """
    blob, expected = build_import_layout_elf(primary, per_library_stub_sections=True)
    image = bytearray(blob)
    nid_section = Elf(blob, base=0).sec(".rodata.sceNid")
    run = (nid_section["addr"] + nid_section["size"] + 15) & ~7
    entry = _entry_offset(blob, moved)
    old_sym = struct.unpack_from("<I", image, entry + 16)[0]
    struct.pack_into("<I", image, entry + 16, run)
    name, nids = primary[moved]
    expected = {addr: value for addr, value in expected.items()
                if not old_sym <= addr < old_sym + 8 * len(nids)}
    expected.update({run + 8 * k: (name, nid) for k, nid in enumerate(nids)})
    return bytes(image), expected


class CodegenImportCompatibilityTests(unittest.TestCase):
    def _parse(self, blob: bytes):
        with tempfile.TemporaryDirectory(prefix="imports-codegen-") as tmp:
            path = Path(tmp) / "fixture.elf"
            path.write_bytes(blob)
            return imports._import_model(Elf(str(path), base=0))

    def test_section_tail_uses_consistent_window_prefix(self) -> None:
        windows = [("SynthAlpha", 0, 2), ("SynthBeta", 2, 1)]
        nids = [0x11000001, 0x11000002, 0x11000003]
        stubs, findings = self._parse(
            build_interleaved_import_elf(
                windows, nids, corrupt="nid_region_mismatch"
            )
        )
        self.assertEqual(len(stubs), len(nids))
        self.assertEqual([nid for _lib, nid in stubs.values()], nids)
        self.assertTrue(any("unreferenced tail" in finding for finding in findings))

    def test_exactly_paired_sections_have_no_tail_diagnostic(self) -> None:
        _stubs, findings = self._parse(
            build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS)
        )
        self.assertFalse(any("unreferenced tail" in finding for finding in findings))

    def test_zero_function_window_does_not_read_unused_library_name(self) -> None:
        nid = 0x11000001
        blob = bytearray(build_interleaved_import_elf(
            [("UnusedLibrary", 0, 0), ("SynthAlpha", 0, 1)], [nid]
        ))
        elf = Elf(bytes(blob), base=0)
        module_info = elf.sec(".rodata.sceModuleInfo")
        header = elf.read_at_vaddr(module_info["addr"], 52)
        libstub = struct.unpack("<I", header[44:48])[0]
        import_entry_offset = DATA_FILE_OFF + (libstub - BASE_VADDR)
        # The fixture helper treats a zero function count as a variable-only
        # window. Make this an empty window so the test isolates the guarantee
        # that unused library names are not dereferenced.
        struct.pack_into("<B", blob, import_entry_offset + 9, 0)
        name_pointer_offset = import_entry_offset
        struct.pack_into("<I", blob, name_pointer_offset, 0x00100000)

        stubs, _findings = self._parse(bytes(blob))

        self.assertEqual(list(stubs.values()), [("SynthAlpha", nid)])

    def test_cli_env_elf_with_space_separated_toml_and_missing_toml_value(self) -> None:
        blob = build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS)
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            elf_path = Path(tmp) / "fixture.elf"
            toml_path = Path(tmp) / "out.toml"
            elf_path.write_bytes(blob)
            import os
            with unittest.mock.patch.dict(os.environ, {"GAME_ELF": str(elf_path)}):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    rc = imports.main(["imports.py", "--env-elf", "0x0", "--toml", str(toml_path)])
                self.assertEqual(rc, 0)
                self.assertTrue(toml_path.exists())
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    rc_missing = imports.main(["imports.py", "--env-elf", "0x0", "--toml"])
                self.assertEqual(rc_missing, 2)


class MappedSpanContractTests(unittest.TestCase):
    """Import-table spans are bounded by the image's read contract, not its internals."""

    def test_a_span_past_the_segment_file_image_is_unmapped(self) -> None:
        blob = build_import_elf(PRIMARY)
        elf = Elf(blob, base=0)
        (seg,) = [s for s in elf.segments if s["type"] == 1]
        end = seg["vaddr"] + seg["filesz"]
        self.assertGreater(len(blob), seg["off"] + seg["filesz"], "file bytes follow the segment")
        # read_at_vaddr stops at the segment's file image: it returns the 4 bytes that are mapped,
        # never the file bytes past the segment, and read_mapped_span refuses the short span.
        self.assertEqual(len(elf.read_at_vaddr(end - 4, 8)), 4)
        self.assertIsNone(elf.read_mapped_span(end - 4, 8))
        self.assertIsNone(imports._read_mapped(elf, end - 4, 8))
        self.assertEqual(elf.read_mapped_span(end - 8, 8), elf.read_at_vaddr(end - 8, 8))
        self.assertEqual(imports._read_mapped(elf, end - 8, 8), elf.read_at_vaddr(end - 8, 8))
        self.assertEqual(elf.read_mapped_span(end, 0), b"")

    def test_an_image_with_only_the_read_contract_is_bounded_by_it(self) -> None:
        class OneSpanImage:
            """Serves exactly one span's bytes; no analyze.Elf attributes."""

            def read_at_vaddr(self, address: int, size: int) -> bytes | None:
                start = address - 0x1000
                return bytes(range(16))[start:start + size] if 0 <= start and start + size <= 16 else None

        self.assertEqual(imports._read_mapped(OneSpanImage(), 0x1004, 4), bytes((4, 5, 6, 7)))
        self.assertIsNone(imports._read_mapped(OneSpanImage(), 0x100C, 8))

    def test_an_empty_import_table_at_an_unmapped_address_has_no_windows(self) -> None:
        # A module that imports nothing may leave libstub == libstubend == 0; rebased to the
        # load base, that names no mapped byte. The table reads nothing, so it is empty, not
        # invalid; a non-empty table there is still refused.
        class ModuleInfoOnlyImage:
            base = 0x08A00000

            def __init__(self, libstub: int, libstubend: int) -> None:
                self.info = bytes(44) + struct.pack("<2I", libstub, libstubend)

            def sec(self, name: str) -> dict[str, int] | None:
                return {"addr": 0x08804000} if name == ".rodata.sceModuleInfo" else None

            def read_at_vaddr(self, address: int, size: int) -> bytes | None:
                # Only the module-info record is mapped; the rebased 0 is not.
                start = address - 0x08804000
                return self.info[start:start + size] if 0 <= start and start + size <= 52 else None

        windows, variable_tables, base = imports._walk_import_windows(ModuleInfoOnlyImage(0, 0))
        self.assertEqual((windows, variable_tables, base), ([], [], 0x08A00000))
        with self.assertRaises(imports.ImportTableError) as raised:
            imports._walk_import_windows(ModuleInfoOnlyImage(0, 0x14))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")


class RetailImportLayoutTests(unittest.TestCase):
    """Real PSP import-table layouts the analyzer models (synthetic bytes)."""

    def _model(self, blob: bytes):
        return imports._import_model(Elf(blob, base=0))

    def _boundary(self, blob: bytes) -> imports.ImportTableError:
        with self.assertRaises(imports.ImportTableError) as raised:
            self._model(blob)
        return raised.exception

    def test_nid_section_head_with_per_library_stub_sections(self) -> None:
        # A linker that emits one .sceStub.text.<library> section per library
        # (and no .sceStub.text) and reserves zero words at the start of
        # .rodata.sceNid, with the libraries laid out in reverse table order.
        blob, expected = build_import_layout_elf(
            PRIMARY, nid_head_words=6, per_library_stub_sections=True,
            reverse_primary_layout=True,
        )
        stubs, findings = self._model(blob)
        self.assertEqual(stubs, expected)
        self.assertEqual(findings, [
            ".rodata.sceNid has an unreferenced head of 6 NID words; "
            "using the window-paired run (6 slots)"
        ])

    def test_nid_section_head_and_tail_use_the_window_run(self) -> None:
        blob, expected = build_import_layout_elf(PRIMARY, nid_head_words=2, nid_tail_words=3)
        stubs, findings = self._model(blob)
        self.assertEqual(stubs, expected)
        self.assertIn("unreferenced head of 2 NID words and a tail of 3", findings[0])

    def test_nid_section_tail_names_the_nid_section(self) -> None:
        blob, expected = build_import_layout_elf(PRIMARY, nid_tail_words=1)
        stubs, findings = self._model(blob)
        self.assertEqual(stubs, expected)
        self.assertEqual(findings, [
            ".rodata.sceNid has an unreferenced tail of 1 NID word; "
            "using the window-paired run (6 slots)"
        ])

    def test_unreferenced_stub_slots_without_nid_pairing_fail_closed(self) -> None:
        # Stub slots are code: a slot no window claims has no NID when the
        # sections do not pair 1:1, on either side of the window run.
        for head, tail, words in ((0, 1, "0 stub slots before and 1 stub slot after"),
                                  (2, 0, "2 stub slots before and 0 stub slots after")):
            with self.subTest(head=head, tail=tail):
                blob, _expected = build_import_layout_elf(
                    PRIMARY, stub_head_slots=head, stub_tail_slots=tail)
                exc = self._boundary(blob)
                self.assertEqual(exc.code, "ANALYZER_IMPORT_REGIONS_MISMATCH")
                self.assertIn(f".sceStub.text has {words} the import windows", str(exc))

    def test_unclaimed_stub_slots_with_paired_nid_words_use_the_section_pairing(self) -> None:
        # One extra stub slot and one extra NID word keep the sections 1:1:
        # the psp-fixup-imports global pairing names the unclaimed slot.
        blob, expected = build_import_layout_elf(PRIMARY, stub_tail_slots=1, nid_tail_words=1)
        stubs, findings = self._model(blob)
        extra = max(expected) + 8
        self.assertEqual(stubs, {**expected, extra: (imports.UNATTRIBUTED_LIBRARY, 0)})
        self.assertEqual(findings, ["stub slots not covered by any library window: 1 positions [6]"])

    def test_detached_windows_pair_by_their_own_runs(self) -> None:
        # Imports from a game-supplied module: stubs inside .text, NIDs after
        # the library name, both outside the named import sections.
        blob, expected = build_import_layout_elf(PRIMARY, detached=DETACHED)
        stubs, findings = self._model(blob)
        self.assertEqual(stubs, expected)
        self.assertEqual(findings, [
            "import windows outside the named import sections: 2 windows, "
            "3 slots paired by their own runs"
        ])

    def test_detached_runs_do_not_fill_the_gap_between_them(self) -> None:
        # Same pairing offset, one unused slot apart: no window claims the gap,
        # and there is no fixup region outside the named sections to recover it
        # from, so it must not become an import stub.
        blob, expected = build_import_layout_elf(
            PRIMARY, detached=DETACHED, detached_gap_slots=1)
        stubs, _findings = self._model(blob)
        self.assertEqual(stubs, expected)
        first_run = [a for a, (lib, _nid) in expected.items() if lib == "SynthModuleOne"]
        self.assertNotIn(max(first_run) + 8, stubs)

    def test_overlapping_detached_runs_fail_closed(self) -> None:
        blob, _expected = build_import_layout_elf(PRIMARY, detached=DETACHED)
        image = bytearray(blob)
        first = _entry_offset(blob, len(PRIMARY))
        second = _entry_offset(blob, len(PRIMARY) + 1)
        first_sym = struct.unpack_from("<I", image, first + 16)[0]
        struct.pack_into("<I", image, second + 16, first_sym + 8)
        exc = self._boundary(bytes(image))
        self.assertEqual(exc.code, "ANALYZER_IMPORT_REGIONS_MISMATCH")
        self.assertIn("overlap", str(exc))

    def test_window_half_inside_the_named_sections_fails_closed(self) -> None:
        # NID run inside .rodata.sceNid but stub run moved into .text: the
        # window belongs to the named region and is inconsistent with it.
        blob, _expected = build_import_layout_elf(PRIMARY, detached=DETACHED)
        image = bytearray(blob)
        detached_sym = struct.unpack_from(
            "<I", image, _entry_offset(blob, len(PRIMARY)) + 16)[0]
        struct.pack_into("<I", image, _entry_offset(blob, 1) + 16, detached_sym)
        exc = self._boundary(bytes(image))
        self.assertEqual(exc.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("is not an 8-byte slot of the stub region", str(exc))

    def test_no_window_in_the_named_sections_fails_closed(self) -> None:
        blob, _expected = build_import_layout_elf([], detached=DETACHED)
        exc = self._boundary(blob)
        self.assertEqual(exc.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("no import window lies in the named import sections", str(exc))

    def test_window_with_its_own_stub_run_pairs_by_that_run(self) -> None:
        # The last library's stubs sit apart from the stub block while its NIDs
        # end .rodata.sceNid: the loader patches that window's slots from its own
        # NIDs, so it pairs by its own run instead of failing the 1:1 rule.
        blob, expected = _own_stub_run_layout(PRIMARY, moved=2)
        stubs, findings = self._model(blob)
        self.assertEqual(stubs, expected)
        self.assertEqual(findings, [
            ".rodata.sceNid has a tail of 2 NID words outside the window-paired run "
            "(4 slots); 2 NID words of it belong to windows paired by their own stub runs",
            "import windows outside the named import sections: 1 windows, "
            "2 slots paired by their own runs",
        ])

    def test_own_stub_run_split_keeps_its_edges(self) -> None:
        cases = {
            # Two windows at two offsets: no majority says which one moved.
            "no majority offset": _own_stub_run_layout(PRIMARY[:2], moved=1)[0],
            # The moved window's NIDs sit between the others' NIDs, so the
            # majority's run would not pair 1:1 without it.
            "nid run inside the majority's": _own_stub_run_layout(PRIMARY, moved=1)[0],
        }
        for label, blob in cases.items():
            with self.subTest(label):
                self.assertEqual(self._boundary(blob).code, "ANALYZER_IMPORT_REGIONS_MISMATCH")

    def test_sectionless_windows_with_different_offsets_fail_closed(self) -> None:
        # Without section bounds a detached run cannot be told from a corrupted
        # window, so mixed pairing offsets stay a named boundary.
        blob, _expected, _modinfo = build_stripped_module_elf(PRIMARY, gp=0x00008000)
        image = bytearray(blob)
        first_nid = struct.unpack_from("<I", image, _entry_offset(blob, 0) + 12)[0]
        struct.pack_into("<I", image, _entry_offset(blob, 2) + 12, first_nid)
        exc = self._boundary(bytes(image))
        self.assertEqual(exc.code, "ANALYZER_IMPORT_REGIONS_MISMATCH")


class StrippedModuleInfoTests(unittest.TestCase):
    """SceModuleInfo of section-less inputs comes from the first loadable p_paddr."""

    def test_module_info_with_zero_gp_is_located_through_p_paddr(self) -> None:
        blob, expected, modinfo = build_stripped_module_elf(PRIMARY)
        elf = Elf(blob, base=0)
        self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
        self.assertEqual(imports.parse_imports(elf), expected)
        # Code (with the import stubs) ends where the module metadata starts.
        text = elf.sec(".text")
        self.assertTrue(all(text["addr"] <= a < text["addr"] + text["size"] for a in expected))
        self.assertLessEqual(text["addr"] + text["size"], modinfo)

    def test_p_paddr_wins_over_a_later_false_module_info(self) -> None:
        # The heuristic scan skips the real record (gp == 0) and would accept
        # the later decoy, whose import window has no NID table.
        blob, expected, modinfo = build_stripped_module_elf(PRIMARY, decoy=True)
        elf = Elf(blob, base=0)
        self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
        with contextlib.redirect_stderr(io.StringIO()):
            starts, _ranges = analyze.analyze(elf)
        self.assertTrue(set(expected) <= starts)
        self.assertEqual(imports.parse_imports(elf), expected)

    def test_kernel_mode_bit_of_p_paddr_is_masked(self) -> None:
        blob, expected, modinfo = build_stripped_module_elf(PRIMARY, kernel_bit=True)
        elf = Elf(blob, base=0)
        self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
        self.assertEqual(imports.parse_imports(elf), expected)

    def test_p_paddr_repeating_p_vaddr_falls_back_to_the_scan(self) -> None:
        # A toolchain ELF whose p_paddr is just its load address names no file
        # offset; the scan still finds the record, including one with gp == 0.
        for gp in (0, 0x00008000):
            with self.subTest(gp=hex(gp)):
                blob, expected, modinfo = build_stripped_module_elf(
                    PRIMARY, gp=gp, paddr=BASE_VADDR)
                elf = Elf(blob, base=0)
                self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
                self.assertEqual(imports.parse_imports(elf), expected)

    def test_scan_skips_an_inconsistent_record_before_a_real_gp_zero_one(self) -> None:
        # The earlier false record has a non-zero gp and a long name, but its
        # import span does not split into whole stub-table records.
        blob, expected, modinfo = build_stripped_module_elf(
            PRIMARY, early_decoy=True, paddr=BASE_VADDR)
        elf = Elf(blob, base=0)
        self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
        self.assertEqual(imports.parse_imports(elf), expected)

    def test_scan_accepts_a_short_module_name(self) -> None:
        blob, expected, modinfo = build_stripped_module_elf(
            PRIMARY, name=b"abc", paddr=BASE_VADDR)
        elf = Elf(blob, base=0)
        self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
        self.assertEqual(imports.parse_imports(elf), expected)

    def test_scan_refuses_records_that_are_not_internally_consistent(self) -> None:
        # A non-zero gp: only the consistency proof, not gp, can refuse these.
        blob, _expected, modinfo = build_stripped_module_elf(
            PRIMARY, gp=0x00008000, paddr=BASE_VADDR)
        record = DATA_FILE_OFF + (modinfo - BASE_VADDR)
        cases = {
            # Bytes after the name's terminator: not a NUL-padded name field.
            "unpadded name": (record + 4 + 20, b"X"),
            # An attribute bit PspModuleInfoAttr does not define.
            "undocumented attribute": (record, struct.pack("<H", 0x0100)),
            # No export table and no import table at all.
            "no tables": (record + 44, struct.pack("<II", 0, 0)),
        }
        for label, (offset, patch) in cases.items():
            with self.subTest(label):
                image = bytearray(blob)
                image[offset:offset + len(patch)] = patch
                elf = Elf(bytes(image), base=0)
                self.assertIsNone(elf.sec(".rodata.sceModuleInfo"))

    def test_p_paddr_naming_code_is_not_a_module_info(self) -> None:
        # p_paddr points at instruction words, which do not decode as a
        # record; the scan then finds the real one (non-zero gp here).
        blob, expected, modinfo = build_stripped_module_elf(
            PRIMARY, gp=0x00008000, paddr=DATA_FILE_OFF)
        elf = Elf(blob, base=0)
        self.assertEqual(elf.sec(".rodata.sceModuleInfo")["addr"], modinfo)
        self.assertEqual(imports.parse_imports(elf), expected)


def _section_header_offset(blob: bytes, name: bytes) -> int:
    """File offset of the section header named ``name`` in an ELF32 image."""
    e_shoff = struct.unpack_from("<I", blob, 32)[0]
    e_shnum, e_shstrndx = struct.unpack_from("<HH", blob, 48)
    str_hdr = e_shoff + 40 * e_shstrndx
    str_off, str_size = struct.unpack_from("<II", blob, str_hdr + 16)
    names = blob[str_off:str_off + str_size]
    for index in range(e_shnum):
        header = e_shoff + 40 * index
        start = struct.unpack_from("<I", blob, header)[0]
        end = names.find(b"\0", start)
        if names[start:end] == name:
            returned: int = header
            return returned
    raise KeyError(name)


class AuditAnalyzerParityTests(unittest.TestCase):
    """The strict audit parser and the analyzer agree on every #773 layout.

    Both parsers pair stub slots with NIDs through one layout model. A layout the
    analyzer maps must be mapped identically by the audit (same stub map and the
    same findings). A layout the analyzer refuses must be refused by the audit too,
    with the same boundary code wherever the audit names one.
    """

    def _analyze(self, blob: bytes):
        """Return ("accepted", stubs, findings) or ("refused", code or None)."""
        try:
            stubs, findings = imports._import_model(Elf(blob, base=0))
        except imports.ImportTableError as exc:
            return ("refused", exc.code)
        except ValueError:
            # Rejected by the ELF envelope before the import model runs.
            return ("refused", None)
        return ("accepted", stubs, findings)

    def assertParity(self, blob: bytes, *, accepted: bool, label: str) -> None:
        with self.subTest(label):
            model = self._analyze(blob)
            if model[0] == "refused":
                self.assertFalse(accepted, f"analyzer refused a layout that must map: {model[1]}")
                with self.assertRaises(psp_import_table.ImportTableError) as audit:
                    psp_import_table.parse_import_table(blob)
                audit_code = getattr(audit.exception, "code", None)
                if model[1] is not None and audit_code is not None:
                    self.assertEqual(audit_code, model[1])
                return
            self.assertTrue(accepted, "analyzer accepted a layout that must be refused")
            _kind, stubs, findings = model
            table = psp_import_table.parse_import_table(blob)
            self.assertEqual({f.stub_addr: (f.library, f.nid) for f in table.funcs}, stubs)
            self.assertEqual(table.findings, findings)

    def test_accepted_layouts_map_identically(self) -> None:
        nids = [0x11000001, 0x11000002, 0x11000003]
        cases = {
            "plain sectioned": build_import_layout_elf(PRIMARY),
            "nid head, per-library stubs, reversed": build_import_layout_elf(
                PRIMARY, nid_head_words=6, per_library_stub_sections=True,
                reverse_primary_layout=True),
            "nid head and tail": build_import_layout_elf(PRIMARY, nid_head_words=2, nid_tail_words=3),
            "nid tail": build_import_layout_elf(PRIMARY, nid_tail_words=1),
            "stub tail with a paired nid tail": build_import_layout_elf(
                PRIMARY, stub_tail_slots=1, nid_tail_words=1),
            "detached runs": build_import_layout_elf(PRIMARY, detached=DETACHED),
            "detached runs with a gap": build_import_layout_elf(
                PRIMARY, detached=DETACHED, detached_gap_slots=1),
            "padded section table": build_import_layout_elf(PRIMARY, padding_sections=600),
            "duplicate nid section header": build_import_layout_elf(
                PRIMARY, duplicate_nid_section=True),
            "window with its own stub run": _own_stub_run_layout(PRIMARY, moved=2),
        }
        for label, (blob, expected) in cases.items():
            self.assertParity(blob, accepted=True, label=label)
            if label == "stub tail with a paired nid tail":
                # The one extra stub slot pairs with the extra NID word, unclaimed.
                expected = {**expected, max(expected) + 8: (imports.UNATTRIBUTED_LIBRARY, 0)}
            self.assertEqual(self._analyze(blob)[1], expected, label)
        self.assertParity(
            build_interleaved_import_elf([("SynthAlpha", 0, 2), ("SynthBeta", 2, 1)], nids,
                                         corrupt="nid_region_mismatch"),
            accepted=True, label="interleaved window prefix with nid tail")
        self.assertParity(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS),
                          accepted=True, label="interleaved shape, sectioned")
        self.assertParity(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS,
                                                       sectionless=True),
                          accepted=True, label="interleaved shape, sectionless")

    def test_stripped_module_info_layouts_map_identically(self) -> None:
        for label, kwargs in (
            ("stripped gp zero", {}),
            ("stripped gp set with decoy", {"gp": 0x8000, "decoy": True}),
            ("stripped kernel bit", {"kernel_bit": True}),
        ):
            blob, expected, _modinfo = build_stripped_module_elf(PRIMARY, **kwargs)
            self.assertParity(blob, accepted=True, label=label)
            self.assertEqual(self._analyze(blob)[1], expected, label)

    def test_refused_layouts_are_refused_by_both(self) -> None:
        blob, _expected = build_import_layout_elf(PRIMARY, detached=DETACHED)
        overlapping = bytearray(blob)
        first = _entry_offset(blob, len(PRIMARY))
        second = _entry_offset(blob, len(PRIMARY) + 1)
        struct.pack_into("<I", overlapping, second + 16,
                         struct.unpack_from("<I", overlapping, first + 16)[0] + 8)

        half_inside = bytearray(blob)
        struct.pack_into("<I", half_inside, _entry_offset(blob, 1) + 16,
                         struct.unpack_from("<I", blob, _entry_offset(blob, len(PRIMARY)) + 16)[0])

        stripped, _expected, _modinfo = build_stripped_module_elf(PRIMARY, gp=0x8000)
        mixed = bytearray(stripped)
        struct.pack_into("<I", mixed, _entry_offset(stripped, 2) + 12,
                         struct.unpack_from("<I", stripped, _entry_offset(stripped, 0) + 12)[0])

        cases = {
            "stub head slots": build_import_layout_elf(PRIMARY, stub_head_slots=2)[0],
            "stub tail slots": build_import_layout_elf(PRIMARY, stub_tail_slots=1)[0],
            "overlapping detached runs": bytes(overlapping),
            "window half inside the named sections": bytes(half_inside),
            "no window in the named sections": build_import_layout_elf([], detached=DETACHED)[0],
            "sectionless windows at mixed offsets": bytes(mixed),
            "interleaved stub tail with nid tail": build_interleaved_import_elf(
                INTERLEAVED_SHAPE, INTERLEAVED_NIDS, corrupt="nid_region_mismatch"),
            "interleaved nid tail, sectionless variable window": build_interleaved_import_elf(
                INTERLEAVED_SHAPE, INTERLEAVED_NIDS, sectionless=True,
                corrupt="nid_region_mismatch"),
        }
        for label, case in cases.items():
            self.assertParity(case, accepted=False, label=label)

    def test_all_malformed_fixtures_are_refused_by_both(self) -> None:
        libs = [("LibOne", [0x11111111, 0x22222222])]
        for corrupt in import_audit_gate.MALFORMED_FIXTURES:
            if corrupt == "sectionless_bad_paddr":
                continue  # covered by test_module_info_scan_fallback_is_analyzer_only
            for sectionless in (False, True):
                blob = build_import_elf(libs, corrupt=corrupt, sectionless=sectionless)
                self.assertParity(
                    blob, accepted=False,
                    label=f"malformed={corrupt}, sectionless={sectionless}",
                )

    def test_unterminated_export_library_name_raises_import_table_error(self) -> None:
        blob = build_module_elf([SYSLIB_EXPORT, ("A" * 1100, 0x4001, [0x51000001], [])])
        elf = Elf(blob, base=0)
        with self.assertRaises(imports.ImportTableError):
            imports.function_exports(elf, {})

    def test_variable_imports_map_the_same_functions_in_both(self) -> None:
        # The interleaved builder emits a variable-only entry (numVars 1, six words)
        # with a null variable-stub pointer; map that pointer to the module info. The
        # variables are linked at run time, so both parsers map the one function stub.
        blob = bytearray(build_interleaved_import_elf(
            [("SynthAlpha", 0, 1), ("SynthVariables", 1, 0)], [0x11000001]))
        struct.pack_into("<I", blob, _entry_offset(bytes(blob), 1) + 20, BASE_VADDR)
        model = self._analyze(bytes(blob))
        self.assertEqual(model[0], "accepted", model)
        self.assertEqual([lib_nid for lib_nid in model[1].values()], [("SynthAlpha", 0x11000001)])
        self.assertParity(bytes(blob), accepted=True, label="variable imports")

    def test_malformed_envelopes_are_refused_by_both(self) -> None:
        blob, _expected = build_import_layout_elf(PRIMARY)
        past_eof = bytearray(blob)
        header = _section_header_offset(blob, b".rodata.sceNid")
        struct.pack_into("<I", past_eof, header + 20, len(blob) + 0x100)
        filesz_over_memsz = bytearray(blob)
        struct.pack_into("<I", filesz_over_memsz, 52 + 20,
                         struct.unpack_from("<I", blob, 52 + 16)[0] - 4)
        self.assertParity(bytes(past_eof), accepted=False, label="section past end of file")
        self.assertParity(bytes(filesz_over_memsz), accepted=False, label="PT_LOAD filesz above memsz")

    def test_module_info_scan_fallback_is_analyzer_only(self) -> None:
        # The analyzer scans for a consistent SceModuleInfo when p_paddr names no
        # record; the audit does not mirror the scan and refuses such an input.
        blob, expected, _modinfo = build_stripped_module_elf(PRIMARY, gp=0x8000, paddr=BASE_VADDR)
        self.assertEqual(self._analyze(blob)[1], expected)
        with self.assertRaisesRegex(psp_import_table.ImportTableError, "not inside any loaded file range"):
            psp_import_table.parse_import_table(blob)


def _vaddr_offset(blob: bytes, vaddr: int) -> int:
    """File offset of a mapped guest address in a synthetic fixture."""
    e_phoff = struct.unpack_from("<I", blob, 28)[0]
    e_phnum = struct.unpack_from("<H", blob, 44)[0]
    for index in range(e_phnum):
        head = e_phoff + 32 * index
        kind, offset, segment, _paddr, filesz = struct.unpack_from("<IIIII", blob, head)
        if kind == 1 and segment <= vaddr < segment + filesz:
            return int(offset) + (vaddr - int(segment))
    raise KeyError(hex(vaddr))


def _module_info_offset(blob: bytes) -> int:
    """File offset of the fixture's SceModuleInfo record."""
    return _vaddr_offset(blob, Elf(blob, base=0).sec(".rodata.sceModuleInfo")["addr"])


def _stub_entry_offset(blob: bytes, index: int) -> int:
    """File offset of PspLibStubEntry ``index``."""
    libstub = struct.unpack_from("<I", blob, _module_info_offset(blob) + 44)[0]
    return _vaddr_offset(blob, libstub) + 20 * index


def _export_entry_offset(blob: bytes, index: int) -> int:
    """File offset of SceLibraryEntryTable entry ``index``."""
    entries = struct.unpack_from("<I", blob, _module_info_offset(blob) + 36)[0]
    return _vaddr_offset(blob, entries) + 16 * index


def _export_table_offset(blob: bytes, index: int) -> int:
    """File offset of entry ``index``'s NID-and-address table."""
    entry = _export_entry_offset(blob, index)
    table = struct.unpack_from("<I", blob, entry + 12)[0]
    return _vaddr_offset(blob, table)


def _patch_entry_word(blob: bytes, index: int, offset: int, fmt: str, value: int) -> bytes:
    """Copy ``blob`` with one PspLibStubEntry field replaced."""
    image = bytearray(blob)
    struct.pack_into(fmt, image, _stub_entry_offset(blob, index) + offset, value)
    return bytes(image)


class _RelativePointerImage:
    """A synthetic mapped guest image whose import pointers are stored relative to its base.

    The analyzer rebases every pointer below the load base, so the records here hold
    image offsets while the read contract serves absolute addresses: the unrelocated
    form a relocatable PRX has before the loader fixes it up.
    """

    def __init__(self, data: bytes, base: int = 0x08800000) -> None:
        self.data = bytes(data)
        self.base = base

    def sec(self, name: str):
        if name == ".rodata.sceModuleInfo":
            return {"addr": self.base, "size": 52}
        if name in (".sceStub.text", ".rodata.sceNid"):
            return {"addr": self.base + 0x40, "size": 0}
        return None

    def read_at_vaddr(self, address: int, size: int):
        start = address - self.base
        if start < 0 or start + size > len(self.data):
            return None
        return self.data[start:start + size]

    def read_mapped_span(self, address: int, size: int):
        return self.read_at_vaddr(address, size)


class _SectionImage:
    """A mapped guest image that serves one named section verbatim."""

    def __init__(self, data: bytes, name: str, offset: int, size: int,
                 base: int = 0x08800000) -> None:
        self.data = bytes(data)
        self.base = base
        self.name = name
        self.offset = offset
        self.size = size

    def sec(self, name: str):
        if name != self.name:
            return None
        return {"addr": self.base + self.offset, "size": self.size}

    def read_at_vaddr(self, address: int, size: int):
        start = address - self.base
        if start < 0 or start + size > len(self.data):
            return None
        return self.data[start:start + size]

    def read_mapped_span(self, address: int, size: int):
        return self.read_at_vaddr(address, size)


def _variable_image(
    references: list[tuple[int, int]],
    *,
    size_words: int = 6,
    libstub_words: int | None = None,
    vstub_offset: int = 0x200,
    name_pointer: int = 0x100,
    num_variables: int = 1,
) -> _RelativePointerImage:
    """One variable import whose reference list is ``references`` as (relocation type, site offset)."""
    entry, name, refs, nid = 0x40, 0x100, 0x300, 0x51000001
    span = size_words if libstub_words is None else libstub_words
    data = bytearray(0x10000)
    struct.pack_into("<HH28sI4I", data, 0, 0, 0x0101, b"SynthVariables", 0x8000,
                     0, 0, entry, entry + span * 4)
    struct.pack_into("<IHHBBHII", data, entry, name_pointer, 0x0101, 0x0009,
                     size_words, num_variables, 0, 0, 0)
    struct.pack_into("<I", data, entry + 20, vstub_offset)
    if vstub_offset:
        struct.pack_into("<II", data, vstub_offset, refs, nid)
    data[name:name + 15] = b"SynthVariables\0"
    for index, (kind, offset) in enumerate(references):
        struct.pack_into("<I", data, refs + 4 * index, (kind << 26) | (offset >> 2))
        struct.pack_into("<I", data, offset, 0)
    struct.pack_into("<I", data, refs + 4 * len(references), 0)
    return _RelativePointerImage(bytes(data))


class ReadContractPinTests(unittest.TestCase):
    """The read contract at the edges of the 32-bit guest space and of a span."""

    def test_a_one_byte_span_at_the_top_of_the_address_space_is_mapped(self) -> None:
        class TopByteImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes | None:
                return b"\0" if (address, size) == (0xFFFFFFFF, 1) else None

        self.assertEqual(imports._read_mapped(TopByteImage(), 0xFFFFFFFF, 1), b"\0")

    def test_a_zero_byte_span_is_mapped_and_reads_empty(self) -> None:
        class EmptyImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return b""

        self.assertEqual(imports._read_mapped(EmptyImage(), 0x1000, 0), b"")

    def test_a_negative_address_is_refused_before_the_image_is_asked(self) -> None:
        class PermissiveImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return bytes(size)

        self.assertIsNone(imports._read_mapped(PermissiveImage(), -4, 4))

    def test_an_over_long_read_is_unmapped(self) -> None:
        class LongImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return bytes(size + 4)

        self.assertIsNone(imports._read_mapped(LongImage(), 0x1000, 4))

    def test_the_image_span_contract_wins_over_a_start_only_reader(self) -> None:
        class DisagreeingImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return bytes(size)

            def read_mapped_span(self, address: int, size: int) -> None:
                return None

        self.assertIsNone(imports._read_mapped(DisagreeingImage(), 0x1000, 4))

    def test_the_last_guest_string_byte_is_readable(self) -> None:
        class TopByteImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes | None:
                return b"\0" if (address, size) == (0xFFFFFFFF, 1) else None

        self.assertEqual(imports._read_guest_cstr(TopByteImage(), 0xFFFFFFFF, max_bytes=8), "")

    def test_a_zero_max_bytes_budget_is_refused(self) -> None:
        class ZeroFilledImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return bytes(size)

        with self.assertRaises(ValueError):
            imports._read_guest_cstr(ZeroFilledImage(), 0x1000, max_bytes=0)

    def test_a_pointer_at_or_above_the_base_is_already_absolute(self) -> None:
        self.assertEqual(imports._rebase(0, BASE_VADDR), 0)
        self.assertEqual(imports._rebase(0x40, BASE_VADDR), BASE_VADDR + 0x40)
        self.assertEqual(imports._rebase(BASE_VADDR, BASE_VADDR), BASE_VADDR)
        self.assertEqual(imports._rebase(BASE_VADDR + 8, BASE_VADDR), BASE_VADDR + 8)


class LibraryNamePinTests(unittest.TestCase):
    """Guest library names cross a trust boundary: bounded, deterministic, reversible."""

    def test_a_name_of_exactly_128_bytes_is_accepted(self) -> None:
        name = "L" * 128
        blob = build_import_elf([(name, [0x22000001])])
        self.assertEqual(list(imports.parse_imports(Elf(blob, base=0)).values()),
                         [(name, 0x22000001)])

    def test_a_name_of_129_bytes_is_refused(self) -> None:
        blob = build_import_elf([("L" * 129, [0x22000001])])
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")

    def test_a_name_escapes_every_byte_outside_the_safe_alphabet(self) -> None:
        blob = build_import_elf([("Synth*F\\le", [0x22000001])])
        self.assertEqual(list(imports.parse_imports(Elf(blob, base=0)).values()),
                         [("Synth%2AF%5Cle", 0x22000001)])

    def test_a_dash_stays_unescaped(self) -> None:
        blob = build_import_elf([("Synth-Alpha", [0x22000001])])
        self.assertEqual(list(imports.parse_imports(Elf(blob, base=0)).values()),
                         [("Synth-Alpha", 0x22000001)])

    def test_the_decoder_is_the_encoder_inverse(self) -> None:
        self.assertEqual(imports.decode_import_library_name("Synth%2D%2A%25"), b"Synth-*%")
        self.assertEqual(imports.decode_import_library_name("plain_name"), b"plain_name")
        self.assertEqual(imports.decode_import_library_name("caf\u00e9"), b"caf\xe9")


class VariableImportPinTests(unittest.TestCase):
    """Variable imports name their library, NID and every reference site the loader patches."""

    def test_each_relocation_type_names_its_own_site(self) -> None:
        image = _variable_image([(2, 0x8000), (5, 0x8004), (6, 0x8008)])
        (imported,) = imports.variable_imports(image)
        self.assertEqual((imported.library, imported.nid), ("SynthVariables", 0x51000001))
        self.assertEqual(imported.references, (
            ("word32", 0x08800000 + 0x8000),
            ("hi16", 0x08800000 + 0x8004),
            ("lo16", 0x08800000 + 0x8008),
        ))

    def test_the_reference_list_holds_4096_sites_and_refuses_4097(self) -> None:
        (at_limit,) = imports.variable_imports(_variable_image([(2, 0x8000)] * 4096))
        self.assertEqual(len(at_limit.references), 4096)
        with self.assertRaises(imports.ImportTableError):
            imports.variable_imports(_variable_image([(2, 0x8000)] * 4097))

    def test_a_variable_stub_table_may_start_at_any_word(self) -> None:
        (imported,) = imports.variable_imports(_variable_image([(2, 0x8000)], vstub_offset=0x204))
        self.assertEqual(len(imported.references), 1)

    def test_a_variable_entry_needs_six_words_and_a_stub_table_pointer(self) -> None:
        with self.assertRaises(imports.ImportTableError) as short:
            imports.variable_imports(_variable_image([(2, 0x8000)], size_words=5))
        self.assertIn("variable-stub table", str(short.exception))
        with self.assertRaises(imports.ImportTableError) as null:
            imports.variable_imports(_variable_image([(2, 0x8000)], vstub_offset=0))
        self.assertIn("misaligned", str(null.exception))

    def test_a_variable_only_window_without_a_name_is_refused(self) -> None:
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.variable_imports(_variable_image([(2, 0x8000)], name_pointer=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_LIBRARY_NAME_UNMAPPED")

    def test_a_variable_only_table_with_empty_sections_has_no_findings(self) -> None:
        stubs, findings, tables = imports.function_import_model(_variable_image([(2, 0x8000)]))
        self.assertEqual((stubs, findings), ({}, []))
        self.assertEqual([(t.library, t.count) for t in tables], [("SynthVariables", 1)])


class ExportTablePinTests(unittest.TestCase):
    """Exports pair a NID with its own address and refuse a NID with two meanings."""

    def test_variable_exports_pair_each_nid_with_its_own_address(self) -> None:
        blob = build_module_elf([("SynthLib", 0, [0x1001, 0x3000], [0x2001, 0x3001])])
        image = bytearray(blob)
        # The fixture writes one address for every NID; give the two variables their own
        # (the address run follows the four NIDs in the entry table).
        table = _export_table_offset(blob, 0)
        for position, address in ((6, 0x60), (7, 0x61)):
            struct.pack_into("<I", image, table + 4 * position, address)
        exports = imports.variable_exports(Elf(bytes(image), base=0))
        self.assertEqual([(e.library, e.nid, e.address) for e in exports],
                         [("SynthLib", 0x2001, 0x60), ("SynthLib", 0x3001, 0x61)])

    def test_function_exports_are_sorted_by_nid(self) -> None:
        blob = build_module_elf([("SynthLib", 0, [0x3000, 0x1001], [])])
        exports = imports.function_exports(Elf(blob, base=0), {})
        self.assertEqual([nid for nid, _address in exports], [0x1001, 0x3000])

    def test_a_reexported_stub_is_left_out_only_for_the_same_nid(self) -> None:
        blob = build_module_elf([("SynthLib", 0, [0x1001], [])])
        ((nid, address),) = imports.function_exports(Elf(blob, base=0), {})
        self.assertEqual(imports.function_exports(Elf(blob, base=0), {address: ("SynthLib", nid)}), ())
        self.assertEqual(imports.function_exports(Elf(blob, base=0), {address: ("SynthLib", nid + 1)}),
                         ((nid, address),))

    def test_one_nid_exported_at_two_addresses_is_refused(self) -> None:
        blob = build_module_elf([("SynthA", 0, [0x1001], []), ("SynthB", 0, [0x1001], [])])
        image = bytearray(blob)
        for index, address in ((0, 0x40), (1, 0x80)):
            struct.pack_into("<I", image, _export_table_offset(blob, index) + 4, address)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.function_exports(Elf(bytes(image), base=0), {})
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")

    def test_a_one_function_entry_table_is_read_in_full(self) -> None:
        blob = build_module_elf([("SynthLib", 0, [0x1001], [])])
        self.assertEqual(len(imports.function_exports(Elf(blob, base=0), {})), 1)

    def test_a_record_shorter_than_its_header_ends_the_export_table(self) -> None:
        # A record that declares three words ends the table; the bytes that a longer walk
        # would read as a valid record after it must never become exports.
        base, offset, table = 0x08800000, 0x100, 0x340
        data = bytearray(0x1000)
        struct.pack_into("<IHHBBHI", data, offset, 0, 0x0101, 0, 3, 0, 0, 0)
        struct.pack_into("<IHHBBHI", data, offset + 12, base + 0x300, 0x0101, 0, 4, 0, 1,
                         base + table)
        data[0x300:0x309] = b"SynthLib\0"
        struct.pack_into("<II", data, table, 0x1001, 0x40)
        image = _SectionImage(bytes(data), ".lib.ent", offset, 40)
        self.assertEqual(imports.function_exports(image, {}), ())

    def test_a_variable_only_library_still_exports_its_variables(self) -> None:
        blob = build_module_elf([("SynthVars", 0, [], [0x2001])])
        objects = imports.variable_exports(Elf(blob, base=0))
        self.assertEqual([(e.library, e.nid) for e in objects], [("SynthVars", 0x2001)])


class ImportEntryPinTests(unittest.TestCase):
    """PspLibStubEntry bounds and the named boundary a wrapping window reads as."""

    def test_entry_size_bounds_are_five_to_thirty_two_words(self) -> None:
        too_long = _variable_image([(2, 0x8000)], size_words=33, libstub_words=33)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.variable_imports(too_long)
        self.assertIn("outside [5, 32]", str(raised.exception))

        too_short = _variable_image([(2, 0x8000)], size_words=4, libstub_words=5)
        with self.assertRaises(imports.ImportTableError) as undersized:
            imports.variable_imports(too_short)
        self.assertIn("outside [5, 32]", str(undersized.exception))

    def test_a_one_function_window_must_name_its_nid_table(self) -> None:
        blob = build_import_elf([("SynthAlpha", [0x22000001])])
        blob = _patch_entry_word(blob, 0, 12, "<I", 0)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_NID_TABLE_MISSING")

    def test_a_wrapping_stub_span_reads_as_address_arithmetic(self) -> None:
        blob = build_import_elf([("SynthAlpha", [0x22000001])])
        blob = _patch_entry_word(blob, 0, 16, "<I", 0xFFFFFFF8)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertIn("address arithmetic", str(raised.exception))


class CliBoundaryPinTests(unittest.TestCase):
    """The analyzer CLI's argument, base and output boundaries."""

    @staticmethod
    def _fixture(tmp: str) -> Path:
        path = Path(tmp) / "fixture.elf"
        path.write_bytes(build_import_elf([("SynthAlpha", [0x22000001])]))
        return path

    def test_a_bare_hexadecimal_base_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = self._fixture(tmp)
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                rc = imports.main(["imports.py", str(path), "08804000"])
            self.assertEqual(rc, 0)
            self.assertIn("1 stubs across 1 libraries", out.getvalue())

    def test_the_load_base_still_maps_an_absolute_fixture(self) -> None:
        blob = build_import_elf(PRIMARY)
        self.assertEqual(imports.parse_imports(Elf(blob, base=BASE_VADDR)),
                         imports.parse_imports(Elf(blob, base=0)))

    def test_an_unknown_toml_spelling_is_not_a_toml_option(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(imports.main(["imports.py", "--tomlfoo"]), 2)

    def test_env_elf_takes_exactly_one_positional(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = self._fixture(tmp)
            with unittest.mock.patch.dict(os.environ, {"GAME_ELF": str(path)}):
                err = io.StringIO()
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                    rc = imports.main(["imports.py", "--env-elf", "0x0", "extra"])
                self.assertEqual(rc, 2)
                self.assertIn("exactly one positional", err.getvalue())

    def test_an_empty_toml_path_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = self._fixture(tmp)
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                rc = imports.main(["imports.py", str(path), "0x0", "--toml="])
            self.assertEqual(rc, 0)
            self.assertNotIn("wrote", out.getvalue())
            self.assertEqual(sorted(p.name for p in Path(tmp).iterdir()), ["fixture.elf"])

    def test_a_named_boundary_renders_an_empty_subject(self) -> None:
        exc = imports.ImportTableError("ANALYZER_IMPORT_TABLE_INVALID", "bad table")
        self.assertEqual(exc.format_boundary("SynthLib"),
                         "ANALYZER_IMPORT_TABLE_INVALID: SynthLib: bad table")
        self.assertEqual(exc.format_boundary(), "ANALYZER_IMPORT_TABLE_INVALID: bad table")
        self.assertEqual(exc.format_boundary(""), "ANALYZER_IMPORT_TABLE_INVALID: : bad table")


class _HighSegmentImage(_RelativePointerImage):
    """A relative-pointer image that also maps the window at 0x10000000."""

    def read_at_vaddr(self, address: int, size: int):
        if 0x10000000 <= address < 0x10000000 + len(self.data):
            return super().read_at_vaddr(address - 0x10000000 + self.base, size)
        return super().read_at_vaddr(address, size)

    def read_mapped_span(self, address: int, size: int):
        if 0x10000000 <= address < 0x10000000 + len(self.data):
            return super().read_at_vaddr(address - 0x10000000 + self.base, size)
        return super().read_at_vaddr(address, size)


class VariableExportEdgePinTests(unittest.TestCase):
    def test_a_negative_read_size_is_unmapped_without_asking_the_image(self) -> None:
        class AskingImage:
            called = False

            def read_at_vaddr(self, address: int, size: int) -> bytes:
                AskingImage.called = True
                return bytes(size) if size >= 0 else b""

        self.assertIsNone(imports._read_mapped(AskingImage(), 0x1000, -1))
        self.assertFalse(AskingImage.called)
        self.assertFalse(imports._mapped_span(AskingImage(), 0x1000, -1))

    def test_a_span_past_the_guest_space_is_unmapped_without_asking_the_image(self) -> None:
        class AskingImage:
            called = False

            def read_at_vaddr(self, address: int, size: int) -> bytes:
                AskingImage.called = True
                return bytes(size)

        self.assertIsNone(imports._read_mapped(AskingImage(), 0xFFFFFFF0, 0x20))
        self.assertFalse(AskingImage.called)

    def test_an_image_with_only_the_span_reader_is_used(self) -> None:
        class SpanOnlyImage:
            def read_mapped_span(self, address: int, size: int) -> bytes:
                return b"SynthBytes"[:size]

        self.assertEqual(imports._read_mapped(SpanOnlyImage(), 0x1000, 4), b"Synt")

    def test_the_span_reader_wins_over_the_start_reader(self) -> None:
        class BothReadersImage:
            def read_mapped_span(self, address: int, size: int) -> bytes:
                return b"SynthBytes"[:size]

            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return b"WrongBytes"[:size]

        self.assertEqual(imports._read_mapped(BothReadersImage(), 0x1000, 4), b"Synt")

    def test_a_bytearray_read_is_returned_as_bytes(self) -> None:
        class BytearrayImage:
            def read_at_vaddr(self, address: int, size: int) -> bytearray:
                return bytearray(b"SynthBytes"[:size])

        result = imports._read_mapped(BytearrayImage(), 0x1000, 4)
        self.assertIsInstance(result, bytes)
        self.assertEqual(result, b"Synt")

    def test_a_short_variable_entry_record_is_refused(self) -> None:
        image = _variable_image([(2, 0x8000)])
        with self.assertRaises(ValueError) as raised:
            imports._variable_import_table(image, 0x40, bytes(20), 6, "SynthVariables", 1, lambda v: v)
        self.assertTrue(str(raised.exception).startswith("truncated import stub entry at 0x00000040"))

    def test_an_export_record_with_no_counts_is_skipped(self) -> None:
        base, offset, table = 0x08800000, 0x100, 0x340
        data = bytearray(0x1000)
        struct.pack_into("<IHHBBHI", data, offset, base + 0x300, 0x0101, 0, 4, 0, 0, 0)
        struct.pack_into("<IHHBBHI", data, offset + 16, base + 0x300, 0x0101, 0, 4, 0, 1, base + table)
        data[0x300:0x309] = b"SynthLib\x00"
        struct.pack_into("<II", data, table, 0x1001, 0x40)
        image = _SectionImage(bytes(data), ".lib.ent", offset, 32)
        self.assertEqual(imports.function_exports(image, {}), ((0x1001, 0x40),))

    def test_an_export_table_pointer_of_zero_is_refused(self) -> None:
        base, offset = 0x08800000, 0x100
        data = bytearray(0x1000)
        struct.pack_into("<IHHBBHI", data, offset, base + 0x300, 0x0101, 0, 4, 0, 1, 0)
        data[0x300:0x309] = b"SynthLib\x00"

        class ZeroMappingImage(_SectionImage):
            def read_at_vaddr(self, address: int, size: int):
                if address == 0:
                    return bytes(size)
                return super().read_at_vaddr(address, size)

            def read_mapped_span(self, address: int, size: int):
                if address == 0:
                    return bytes(size)
                return super().read_at_vaddr(address, size)

        image = ZeroMappingImage(bytes(data), ".lib.ent", offset, 16)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.function_exports(image, {})
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertEqual(str(raised.exception), "SynthLib export table at 0x00000000 leaves mapped input")

    def test_a_lib_ent_section_without_size_yields_no_exports(self) -> None:
        class NoSizeImage:
            def sec(self, name: str):
                return {"addr": 0x08800100} if name == ".lib.ent" else None

            def read_at_vaddr(self, address: int, size: int):
                return bytes(size)

            def read_mapped_span(self, address: int, size: int):
                return bytes(size)

        self.assertEqual(imports.function_exports(NoSizeImage(), {}), ())
        self.assertEqual(imports.variable_exports(NoSizeImage()), ())

    def test_export_records_advance_by_the_declared_size(self) -> None:
        base, offset, table1, table2 = 0x08800000, 0x100, 0x340, 0x380
        data = bytearray(0x1000)
        struct.pack_into("<IHHBBHI", data, offset, base + 0x300, 0x0101, 0, 6, 0, 1, base + table1)
        struct.pack_into("<IHHBBHI", data, offset + 24, base + 0x300, 0x0101, 0, 4, 0, 1, base + table2)
        data[0x300:0x309] = b"SynthLib\x00"
        struct.pack_into("<II", data, table1, 0x1001, 0x40)
        struct.pack_into("<II", data, table2, 0x2002, 0x80)
        image = _SectionImage(bytes(data), ".lib.ent", offset, 40)
        self.assertEqual(imports.function_exports(image, {}), ((0x1001, 0x40), (0x2002, 0x80)))

    def test_export_trailing_partial_record_is_ignored(self) -> None:
        base, offset, table = 0x08800000, 0x100, 0x340
        data = bytearray(0x1000)
        struct.pack_into("<IHHBBHI", data, offset, base + 0x300, 0x0101, 0, 4, 0, 1, base + table)
        data[0x300:0x309] = b"SynthLib\x00"
        struct.pack_into("<II", data, table, 0x1001, 0x40)
        image = _SectionImage(bytes(data), ".lib.ent", offset, 24)
        self.assertEqual(imports.function_exports(image, {}), ((0x1001, 0x40),))

    def test_a_variable_reference_list_at_zero_is_refused(self) -> None:
        data = bytearray(_variable_image([(2, 0x8000)]).data)
        struct.pack_into("<I", data, 0x200, 0)

        class ZeroMappingImage(_RelativePointerImage):
            def read_at_vaddr(self, address: int, size: int):
                if address < self.base:
                    return bytes(size)
                return super().read_at_vaddr(address, size)

            def read_mapped_span(self, address: int, size: int):
                if address < self.base:
                    return bytes(size)
                return super().read_at_vaddr(address, size)

        image = ZeroMappingImage(bytes(data))
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.variable_imports(image)
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertEqual(str(raised.exception),
                         "SynthVariables variable 0x51000001: reference list at 0x00000000 leaves mapped input")

    def test_second_variable_stub_pair_uses_the_eight_byte_stride(self) -> None:
        data = bytearray(_variable_image([(2, 0x8000)], num_variables=2).data)
        struct.pack_into("<II", data, 0x208, 0x380, 0x51000002)
        struct.pack_into("<II", data, 0x380, (2 << 26) | (0x8004 >> 2), 0)
        image = _RelativePointerImage(bytes(data))
        imported = imports.variable_imports(image)
        self.assertEqual([(item.nid, item.references) for item in imported],
                         [(0x51000001, (("word32", 0x08808000),)), (0x51000002, (("word32", 0x08808004),))])

    def test_a_reference_site_keeps_the_reference_list_segment(self) -> None:
        data = bytearray(_variable_image([(2, 0x8000)]).data)
        struct.pack_into("<I", data, 0x200, 0x10000300)
        image = _HighSegmentImage(bytes(data))
        (imported,) = imports.variable_imports(image)
        self.assertEqual(imported.references, (("word32", 0x10008000),))

    def test_encode_name_refuses_non_bytes(self) -> None:
        with self.assertRaises(TypeError) as raised:
            imports._encode_import_library_name("SynthLib")
        self.assertTrue(str(raised.exception).startswith("raw import-library name must be bytes"))

    def test_guest_cstr_refuses_address_outside_guest_space(self) -> None:
        class EndlessImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return b"A" * size

        with self.assertRaises(ValueError) as raised:
            imports._read_guest_cstr(EndlessImage(), 0x100000000)
        self.assertTrue(str(raised.exception).startswith("invalid guest string address:"))
        with self.assertRaises(ValueError) as non_int:
            imports._read_guest_cstr(EndlessImage(), "0x1000")
        self.assertTrue(str(non_int.exception).startswith("invalid guest string address:"))

    def test_guest_cstr_refuses_negative_max_bytes(self) -> None:
        class EndlessImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return b"A" * size

        with self.assertRaises(ValueError) as raised:
            imports._read_guest_cstr(EndlessImage(), 0x1000, max_bytes=-1)
        self.assertTrue(str(raised.exception).startswith("max_bytes must be positive"))

    def test_guest_cstr_refuses_a_wrapping_address(self) -> None:
        class EndlessImage:
            def read_at_vaddr(self, address: int, size: int) -> bytes:
                return b"A" * size

        with self.assertRaises(ValueError) as raised:
            imports._read_guest_cstr(EndlessImage(), 0xFFFFFFFE, max_bytes=8)
        self.assertTrue(str(raised.exception).startswith("guest string address wraps 32-bit address space"))

    def test_toml_basic_string_refuses_non_string(self) -> None:
        with self.assertRaises(TypeError) as raised:
            imports._toml_basic_string(b"SynthLib")
        self.assertTrue(str(raised.exception).startswith("TOML string value must be str"))

    def test_toml_basic_string_escapes_non_ascii_and_quotes(self) -> None:
        self.assertEqual(imports._toml_basic_string("caf\u00e9"), "\"caf\\u00e9\"")
        self.assertEqual(imports._toml_basic_string('Synth"Lib'), "\"Synth\\\"Lib\"")

    def test_decoder_reads_lowercase_percent_escapes(self) -> None:
        self.assertEqual(imports.decode_import_library_name("Synth%2f%2a"), b"Synth/*")
class _ModuleInfoImage:
    """One mapped SceModuleInfo record and an optional libstub span, at a fixed base."""

    def __init__(self, libstub, libstubend, span=b"", short_module_info=False, drop_entry_reads=0):
        self.base = 0x08800000
        self.libstub = libstub
        self.libstubend = libstubend
        self.span = span
        self.short_module_info = short_module_info
        self.drop_entry_reads = drop_entry_reads
        self.entry_reads = 0

    def sec(self, name):
        if name == ".rodata.sceModuleInfo":
            return {"addr": self.base, "size": 52}
        return None

    def read_at_vaddr(self, address, size):
        if address == self.base:
            if self.short_module_info:
                return bytes(20)
            record = bytes(44) + struct.pack("<2I", self.libstub, self.libstubend)
            return record[:size]
        start = address - (self.base + self.libstub)
        if start == 0 and self.drop_entry_reads:
            self.entry_reads += 1
            if self.entry_reads > self.drop_entry_reads:
                return None
        if 0 <= start and start + size <= len(self.span):
            return self.span[start:start + size]
        return None

    def read_mapped_span(self, address, size):
        return self.read_at_vaddr(address, size)


class _RelativeSectionImage(_RelativePointerImage):
    """Section addresses stored relative to the base, like the entry pointers."""

    def sec(self, name):
        if name == ".rodata.sceModuleInfo":
            return {"addr": self.base, "size": 52}
        if name == ".sceStub.text":
            return {"addr": 0x200, "size": 8}
        if name == ".rodata.sceNid":
            return {"addr": 0x300, "size": 4}
        return None


def _relative_section_image():
    data = bytearray(0x10000)
    entry, name, nid, stub = 0x40, 0x100, 0x300, 0x200
    struct.pack_into("<HH28sI4I", data, 0, 0, 0x0101, b"SynthRel", 0x8000, 0, 0, entry, entry + 20)
    struct.pack_into("<IHHBBHII", data, entry, name, 0x0101, 0x0009, 5, 0, 1, nid, stub)
    data[name:name + 9] = b"SynthRel\0"
    struct.pack_into("<I", data, nid, 0x22000001)
    return _RelativeSectionImage(bytes(data))


class WalkImportWindowsPinTests(unittest.TestCase):
    """_walk_import_windows boundaries the layouts above never reach."""

    def test_a_short_module_info_record_is_refused(self) -> None:
        image = _ModuleInfoImage(0, 0, short_module_info=True)
        with self.assertRaises(ValueError) as raised:
            imports._walk_import_windows(image)
        self.assertIn("truncated .rodata.sceModuleInfo", str(raised.exception))

    def test_a_reversed_libstub_range_is_refused(self) -> None:
        image = _ModuleInfoImage(0x60, 0x40)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports._walk_import_windows(image)
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("libstub range 0x08800060..0x08800040 is reversed or unmapped", str(raised.exception))

    def test_a_libstub_span_shorter_than_one_header_is_refused(self) -> None:
        image = _ModuleInfoImage(0x40, 0x4A, bytes(10))
        with self.assertRaises(imports.ImportTableError) as raised:
            imports._walk_import_windows(image)
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("truncated import stub entry header at 0x08800040", str(raised.exception))

    def test_an_unreadable_entry_span_is_refused(self) -> None:
        entry = struct.pack("<IHHBBHII", 0x100, 0x0101, 9, 5, 0, 0, 0, 0)
        image = _ModuleInfoImage(0x40, 0x54, entry, drop_entry_reads=1)
        with self.assertRaises(ValueError) as raised:
            imports._walk_import_windows(image)
        self.assertIn("truncated import stub entry at 0x08800040", str(raised.exception))

    def test_a_function_window_without_a_library_name_is_refused(self) -> None:
        blob = build_import_elf([("SynthAlpha", [0x22000001])])
        blob = _patch_entry_word(blob, 0, 0, "<I", 0)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_LIBRARY_NAME_UNMAPPED")
        self.assertIn("has imports but a null library-name pointer", str(raised.exception))

    def test_a_wrapping_nid_table_reads_as_address_arithmetic(self) -> None:
        blob = build_import_elf([("SynthAlpha", [0x22000001])])
        blob = _patch_entry_word(blob, 0, 12, "<I", 0xFFFFFFFC)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("import table address arithmetic exceeds 32-bit guest space", str(raised.exception))

    def test_an_unmapped_nid_table_is_refused(self) -> None:
        blob = build_import_elf([("SynthAlpha", [0x22000001])])
        blob = _patch_entry_word(blob, 0, 12, "<I", 0x00100000)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("NID table at 0x00100000 (1 functions) leaves mapped input", str(raised.exception))

    def test_a_misaligned_stub_span_is_refused(self) -> None:
        blob = build_import_elf([("SynthAlpha", [0x22000001])])
        first_sym = struct.unpack_from("<I", blob, _stub_entry_offset(blob, 0) + 16)[0]
        blob = _patch_entry_word(blob, 0, 16, "<I", first_sym + 2)
        with self.assertRaises(imports.ImportTableError) as raised:
            imports.parse_imports(Elf(blob, base=0))
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("function stub span at 0x", str(raised.exception))
        self.assertIn("(1 functions) is misaligned or leaves mapped input", str(raised.exception))


class FunctionWindowsPinTests(unittest.TestCase):
    """function_import_windows returns every window and a tuple of variable tables."""

    def test_windows_come_back_in_table_order_with_a_tuple_of_tables(self) -> None:
        blob = build_import_elf(PRIMARY)
        windows, tables = imports.function_import_windows(Elf(blob, base=0))
        self.assertIsInstance(windows, list)
        self.assertIsInstance(tables, tuple)
        self.assertEqual([window.library for window in windows], ["SynthAlpha", "SynthBeta", "SynthGamma"])
        self.assertEqual([window.count for window in windows], [3, 1, 2])
        self.assertEqual(tables, ())

    def test_an_empty_window_keeps_its_null_placeholder_name(self) -> None:
        nid = 0x11000001
        blob = bytearray(build_interleaved_import_elf([("UnusedLibrary", 0, 0), ("SynthAlpha", 0, 1)], [nid]))
        elf = Elf(bytes(blob), base=0)
        header = elf.read_at_vaddr(elf.sec(".rodata.sceModuleInfo")["addr"], 52)
        libstub = struct.unpack("<I", header[44:48])[0]
        entry_offset = DATA_FILE_OFF + (libstub - BASE_VADDR)
        struct.pack_into("<B", blob, entry_offset + 9, 0)
        struct.pack_into("<I", blob, entry_offset, 0x00100000)
        windows, _tables = imports.function_import_windows(Elf(bytes(blob), base=0))
        self.assertEqual([(window.library, window.count) for window in windows],
                         [("(null)", 0), ("SynthAlpha", 1)])

    def test_relative_section_addresses_are_rebased_before_pairing(self) -> None:
        stubs = imports.parse_imports(_relative_section_image())
        self.assertEqual(stubs, {0x08800000 + 0x200: ("SynthRel", 0x22000001)})


class VariableOnlySectionPinTests(unittest.TestCase):
    """A variable-only table with section content still goes through the layout model."""

    def test_a_variable_only_table_with_section_content_is_refused_by_the_layout(self) -> None:
        class NonemptySectionImage(_RelativePointerImage):
            def sec(self, name):
                if name == ".sceStub.text":
                    return {"addr": self.base + 0x40, "size": 8}
                if name == ".rodata.sceNid":
                    return {"addr": self.base + 0x40, "size": 4}
                return super().sec(name)

        image = NonemptySectionImage(_variable_image([(2, 0x8000)]).data)
        with self.assertRaises(psp_import_table.ImportTableError) as raised:
            imports.function_import_model(image)
        self.assertEqual(raised.exception.code, "ANALYZER_IMPORT_TABLE_INVALID")
        self.assertIn("import stub table has no function windows", str(raised.exception))


class CliOutputPinTests(unittest.TestCase):
    """main() prints sorted libraries and notes, and writes a sorted TOML map."""

    def test_libraries_print_sorted_with_the_stub_and_library_counts(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = Path(tmp) / "fixture.elf"
            libs = [("SynthZeta", [0x22000009, 0x2200000A]), ("SynthAlpha", [0x22000001])]
            path.write_bytes(build_import_elf(libs))
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                rc = imports.main(["imports.py", str(path), "0x0"])
            self.assertEqual(rc, 0)
            lines = out.getvalue().splitlines()
            self.assertEqual(lines, ["imports: 3 stubs across 2 libraries", "  SynthAlpha: 1", "  SynthZeta: 2"])
            self.assertLess(out.getvalue().index("SynthAlpha"), out.getvalue().index("SynthZeta"))

    def test_findings_print_as_notes(self) -> None:
        blob, _expected = build_import_layout_elf(PRIMARY, nid_tail_words=1)
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = Path(tmp) / "fixture.elf"
            path.write_bytes(blob)
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                rc = imports.main(["imports.py", str(path), "0x0"])
            self.assertEqual(rc, 0)
            self.assertIn("note: .rodata.sceNid has an unreferenced tail of 1 NID word", out.getvalue())

    def test_the_toml_map_is_headered_quoted_and_sorted_by_stub(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = Path(tmp) / "fixture.elf"
            detached = [("SynthModuleTwo", [0x33000003]), ("SynthModuleOne", [0x33000001, 0x33000002])]
            blob, _expected = build_import_layout_elf(PRIMARY, detached=detached)
            path.write_bytes(blob)
            toml_path = Path(tmp) / "out.toml"
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                rc = imports.main(["imports.py", str(path), "0x0", f"--toml={toml_path}"])
            self.assertEqual(rc, 0)
            lines = toml_path.read_text(encoding="ascii").splitlines()
            self.assertEqual(lines[0], "# Import map emitted by tools/imports.py: stub address -> (library, NID).")
            self.assertIn('lib = "SynthAlpha"', lines)
            self.assertIn('lib = "SynthModuleOne"', lines)
            stub_lines = [line for line in lines if line.startswith("stub = ")]
            self.assertEqual(stub_lines, sorted(stub_lines))
            _stubs, _findings = imports._import_model(Elf(blob, base=0))
            stub_libs = [f'lib = "{_stubs[addr][0]}"' for addr in sorted(_stubs)]
            self.assertEqual([line for line in lines if line.startswith("lib = ")], stub_libs)

    def test_an_invalid_base_address_is_refused_with_the_project_prefix(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = Path(tmp) / "fixture.elf"
            path.write_bytes(build_import_elf([("SynthAlpha", [0x22000001])]))
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                rc = imports.main(["imports.py", str(path), "0xZZ"])
            self.assertEqual(rc, 2)
            self.assertIn("imports: invalid base address: 0xZZ", err.getvalue())

    def test_an_env_elf_request_without_the_environment_is_refused(self) -> None:
        err = io.StringIO()
        with unittest.mock.patch.dict(os.environ, {}, clear=True):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                rc = imports.main(["imports.py", "--env-elf", "0x0"])
            self.assertEqual(rc, 2)
        self.assertIn("imports: --env-elf was requested but GAME_ELF is not set", err.getvalue())

    def test_a_refused_import_table_is_refused_with_the_project_prefix(self) -> None:
        with tempfile.TemporaryDirectory(prefix="imports-cli-") as tmp:
            path = Path(tmp) / "fixture.elf"
            path.write_bytes(build_import_elf([("SynthAlpha", [0x22000001])], corrupt="null_nid_table"))
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                rc = imports.main(["imports.py", str(path), "0x0"])
            self.assertEqual(rc, 2)
            self.assertIn("imports: import entry at 0x", err.getvalue())
            self.assertIn("functions but null NID table pointer", err.getvalue())


if __name__ == "__main__":
    unittest.main()
