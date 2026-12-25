# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the defensive PSP import-table parser, classifier, and CI gate.

All ELF inputs are synthetic in-memory fixtures from tools/import_fixtures.py;
no game-derived bytes exist in or near these tests.
"""

from __future__ import annotations

import json
from pathlib import Path
import re
import struct
import sys
from typing import Any
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import hle_sources
import import_audit
import import_audit_gate
from import_fixtures import (
    BASE_VADDR,
    INTERLEAVED_NIDS,
    INTERLEAVED_SHAPE,
    MIXED_FIXTURE_LIBS,
    SYSLIB_EXPORT,
    SYSLIB_MODULE_INFO_NID,
    SYSLIB_MODULE_START_NID,
    build_import_elf,
    build_interleaved_import_elf,
    build_module_elf,
)
import psp_import_table
from psp_import_table import (
    ExportTable,
    ExportedLibrary,
    ImportTableError,
    NID_MODULE_BOOTSTART,
    UNATTRIBUTED_LIBRARY,
    parse_export_table,
    parse_import_table,
)

SIMPLE_LIBS = [
    ("SynthAlpha", [0x11111111, 0x22222222]),
    ("SynthBeta", [0x33333333]),
]

# A synthetic manifest exercising all four classifications without depending
# on the live hle.c contents.
# The malformed-input cases mutate this dynamic JSON-shaped fixture.
SYNTH_MANIFEST: dict[str, Any] = {
    "schema": 1,
    "source": "synthetic",
    "registrations": [
        {"nid": "0x11111111", "name": "synthDedicated", "handler": "h_Synth",
         "origin": "static", "classification": "dedicated", "status": "partial"},
        {"nid": "0x22222222", "name": "synthFake", "handler": "h_ok",
         "origin": "static", "classification": "fake_success", "status": "stub"},
        {"nid": "0x33333333", "name": "synthRefused", "handler": "h_SynthRefuse",
         "origin": "static", "classification": "controlled_unsupported",
         "status": "controlled_unsupported"},
    ],
    "findings": [],
}


class ParserTests(unittest.TestCase):
    def test_well_formed_multi_library(self) -> None:
        table = parse_import_table(build_import_elf(SIMPLE_LIBS))
        self.assertEqual(table.libraries, ["SynthAlpha", "SynthBeta"])
        self.assertEqual(
            [(f.library, f.nid) for f in table.funcs],
            [("SynthAlpha", 0x11111111), ("SynthAlpha", 0x22222222), ("SynthBeta", 0x33333333)],
        )
        for f in table.funcs:
            self.assertGreaterEqual(f.stub_addr, BASE_VADDR)

    def test_six_word_entries_parse(self) -> None:
        table = parse_import_table(build_import_elf(SIMPLE_LIBS, entry_size_words=6))
        self.assertEqual(len(table.funcs), 3)

    def test_every_malformed_fixture_is_rejected_cleanly(self) -> None:
        for corrupt in import_audit_gate.MALFORMED_FIXTURES:
            with self.subTest(corrupt=corrupt):
                blob = build_import_elf(MIXED_FIXTURE_LIBS, corrupt=corrupt)
                with self.assertRaises(ImportTableError) as ctx:
                    parse_import_table(blob)
                self.assertTrue(str(ctx.exception), "error must carry a message")

    def test_malformed_fixtures_fail_for_the_intended_reason(self) -> None:
        """Each focused fixture must trip its own check, not an incidental one."""
        expected_fragment = {
            "zero_entry_size": "entry size 0 words",
            "entry_overrun": "runs past libstubend",
            "entry_header_truncated": "truncated",
            "wrapped_nid_table": "NID table",
            "wrapped_stub_area": "wraps the 32-bit space",
            "bad_name_ptr": "library name",
            "unterminated_name": "unterminated",
            "null_nid_table": "null NID table pointer",
            "nid_table_partially_backed": "NID table",
            "stub_table_partially_backed": "function stub span",
            "stub_area_unmapped": "function stub span",
            "stub_area_misaligned": "not 4-byte aligned",
            "stub_range_reversed": "is above libstubend",
            "stubend_past_segment": "not in any loaded range",
            "sectionless_bad_paddr": "not inside any loaded file range",
        }
        for corrupt, fragment in expected_fragment.items():
            with self.subTest(corrupt=corrupt):
                blob = build_import_elf(MIXED_FIXTURE_LIBS, corrupt=corrupt)
                with self.assertRaises(ImportTableError) as ctx:
                    parse_import_table(blob)
                self.assertIn(fragment, str(ctx.exception))

    def test_sectionless_prx_convention_parses_identically(self) -> None:
        """A stripped input (no section headers) resolves SceModuleInfo via
        phdr[0].p_paddr and must yield the same imports as the sectioned form."""
        sectioned = parse_import_table(build_import_elf(MIXED_FIXTURE_LIBS))
        sectionless = parse_import_table(build_import_elf(MIXED_FIXTURE_LIBS, sectionless=True))
        self.assertEqual(sectioned.funcs, sectionless.funcs)
        self.assertEqual(sectioned.libraries, sectionless.libraries)

    def test_sectionless_zero_paddr_is_rejected(self) -> None:
        blob = bytearray(build_import_elf(SIMPLE_LIBS, sectionless=True))
        struct.pack_into("<I", blob, 52 + 12, 0)  # phdr[0].p_paddr = 0
        with self.assertRaises(ImportTableError) as ctx:
            parse_import_table(bytes(blob))
        self.assertIn("cannot locate SceModuleInfo", str(ctx.exception))

    def test_sectionless_kernel_bit_is_masked(self) -> None:
        blob = bytearray(build_import_elf(SIMPLE_LIBS, sectionless=True))
        (paddr,) = struct.unpack_from("<I", blob, 52 + 12)
        struct.pack_into("<I", blob, 52 + 12, paddr | 0x80000000)
        table = parse_import_table(bytes(blob))
        self.assertEqual(len(table.funcs), 3)

    def test_not_an_elf(self) -> None:
        with self.assertRaises(ImportTableError):
            parse_import_table(b"MZ not an elf")

    def test_empty_file(self) -> None:
        with self.assertRaises(ImportTableError):
            parse_import_table(b"")

    def test_wrong_machine_rejected(self) -> None:
        blob = bytearray(build_import_elf(SIMPLE_LIBS))
        struct.pack_into("<H", blob, 18, 3)  # EM_386
        with self.assertRaises(ImportTableError):
            parse_import_table(bytes(blob))

    def test_64_bit_class_rejected(self) -> None:
        blob = bytearray(build_import_elf(SIMPLE_LIBS))
        blob[4] = 2  # ELFCLASS64
        with self.assertRaises(ImportTableError):
            parse_import_table(bytes(blob))

    def test_oversized_file_refused_without_reading(self) -> None:
        old = psp_import_table.MAX_FILE_SIZE
        psp_import_table.MAX_FILE_SIZE = 64
        try:
            with self.assertRaises(ImportTableError):
                parse_import_table(build_import_elf(SIMPLE_LIBS))
        finally:
            psp_import_table.MAX_FILE_SIZE = old

    def test_truncated_section_headers(self) -> None:
        blob = build_import_elf(SIMPLE_LIBS)
        with self.assertRaises(ImportTableError):
            parse_import_table(blob[: len(blob) - 30])

    def test_forged_function_count_is_capped(self) -> None:
        blob = bytearray(build_import_elf([("SynthAlpha", [0x11111111])]))
        # Locate the single stub entry by its name pointer+nid layout and forge
        # numFuncs to a huge value; the parser must refuse before allocating.
        idx = blob.find(struct.pack("<I", 0x11111111))
        self.assertGreater(idx, 0)
        entry = blob.find(struct.pack("<HBB", 0x0009, 5, 0))
        self.assertGreater(entry, 0)
        struct.pack_into("<H", blob, entry + 4, 0xFFFF)  # numFuncs
        with self.assertRaises(ImportTableError):
            parse_import_table(bytes(blob))


class ExportTableTests(unittest.TestCase):
    """SceLibraryEntryTable parsing for the guest-module planner (synthetic modules)."""

    KERNEL_EXPORTS = [
        SYSLIB_EXPORT,
        ("SynthCodec", 0x4001, [0x51000001, 0x51000002], []),
        ("SynthCodec_driver", 0x0001, [0x51000003], [0x51000004]),
    ]

    def test_entries_split_function_and_variable_nids(self) -> None:
        table = parse_export_table(build_module_elf(self.KERNEL_EXPORTS, module_attributes=0x1006))
        self.assertIsNotNone(table)
        assert table is not None
        self.assertEqual(table.module_attributes, 0x1006)
        self.assertTrue(table.kernel_mode)
        self.assertEqual(
            [(lib.name, lib.attributes, lib.function_nids, lib.variable_nids) for lib in table.libraries],
            [
                (None, 0x8000, (SYSLIB_MODULE_START_NID,), (SYSLIB_MODULE_INFO_NID,)),
                ("SynthCodec", 0x4001, (0x51000001, 0x51000002), ()),
                ("SynthCodec_driver", 0x0001, (0x51000003,), (0x51000004,)),
            ],
        )

    def test_user_callable_libraries_follow_the_module_mode(self) -> None:
        kernel = parse_export_table(build_module_elf(self.KERNEL_EXPORTS, module_attributes=0x1006))
        assert kernel is not None
        self.assertEqual([lib.name for lib in kernel.user_callable_libraries()], ["SynthCodec"])
        user = parse_export_table(build_module_elf(self.KERNEL_EXPORTS, module_attributes=0x0006))
        assert user is not None
        self.assertFalse(user.kernel_mode)
        self.assertEqual(
            [lib.name for lib in user.user_callable_libraries()],
            ["SynthCodec", "SynthCodec_driver"],
        )

    def test_sectionless_prx_convention_parses_identically(self) -> None:
        sectioned = parse_export_table(build_module_elf(self.KERNEL_EXPORTS))
        sectionless = parse_export_table(build_module_elf(self.KERNEL_EXPORTS, sectionless=True))
        assert sectioned is not None
        assert sectionless is not None
        self.assertEqual(sectioned, sectionless)

    def test_the_start_routine_is_the_one_the_loader_takes(self) -> None:
        """The rule of sr_prx_start_entry_from_table in src/rt/prx_loader.h."""
        start, boot, other = SYSLIB_MODULE_START_NID, NID_MODULE_BOOTSTART, 0x51000001

        def library(name: str | None, *functions: tuple[int, int]) -> ExportedLibrary:
            return ExportedLibrary(name, 0x8000 if name is None else 0x4001,
                                   tuple(nid for nid, _address in functions), (SYSLIB_MODULE_INFO_NID,),
                                   tuple(address for _nid, address in functions))

        for label, libraries, expected in (
            ("module_bootstart when there is no module_start",
             [library(None, (other, 0x10), (boot, 0x20))], 0x20),
            ("module_start before module_bootstart",
             [library(None, (start, 0x30), (boot, 0x20))], 0x30),
            ("in either order", [library(None, (boot, 0x20), (start, 0x30))], 0x30),
            ("the last of two", [library(None, (start, 0x30), (start, 0x40))], 0x40),
            ("not a named library's, and past an entry without functions",
             [library("Synth", (start, 0x50)), library(None), library(None, (start, 0x30))], 0x30),
            ("only the first nameless entry that has functions",
             [library(None, (other, 0x10)), library(None, (start, 0x30))], None),
            ("none", [library("Synth", (start, 0x50))], None),
        ):
            with self.subTest(label):
                self.assertEqual(ExportTable(0, tuple(libraries)).start_routine(), expected)
        # And as it is read from a file: the address of its own NID.
        image = bytearray(build_module_elf([(None, 0x8000, [other, start], [SYSLIB_MODULE_INFO_NID])]))
        table = image.index(struct.pack("<3I", other, start, SYSLIB_MODULE_INFO_NID))
        struct.pack_into("<3I", image, table + 12, 0x10, 0x30, 0x60)
        read = parse_export_table(bytes(image))
        assert read is not None
        self.assertEqual(read.start_routine(), 0x30)

    def test_image_without_module_info_declares_no_export_table(self) -> None:
        blob = bytearray(build_module_elf(self.KERNEL_EXPORTS, sectionless=True))
        struct.pack_into("<I", blob, 52 + 12, 0)  # phdr[0].p_paddr = 0
        self.assertIsNone(parse_export_table(bytes(blob)))

    def test_fixed_address_module_reads_absolute_pointers(self) -> None:
        table = parse_export_table(
            build_module_elf(self.KERNEL_EXPORTS, e_type=2, base_vaddr=BASE_VADDR)
        )
        assert table is not None
        self.assertEqual(table.libraries[1].function_nids, (0x51000001, 0x51000002))

    def test_malformed_export_tables_fail_for_the_intended_reason(self) -> None:
        cases = {
            "entry_too_short": "entry size 3 words outside",
            "entry_overrun": "runs past ent_end",
            "entry_table_unmapped": "NID table",
            "address_table_truncated": "address table",
            "ent_range_reversed": "is above ent_end",
            "bad_name_ptr": "library name",
        }
        for corrupt, fragment in cases.items():
            with self.subTest(corrupt=corrupt):
                with self.assertRaises(ImportTableError) as ctx:
                    parse_export_table(build_module_elf(self.KERNEL_EXPORTS, corrupt=corrupt))
                self.assertIn(fragment, str(ctx.exception))

    def test_forged_export_count_is_capped(self) -> None:
        blob = bytearray(build_module_elf(self.KERNEL_EXPORTS))
        entry = blob.find(struct.pack("<HBB", 0x4001, 4, 0))
        self.assertGreater(entry, 0)
        struct.pack_into("<H", blob, entry + 4, 0xFFFF)  # function count
        with self.assertRaises(ImportTableError) as ctx:
            parse_export_table(bytes(blob))
        self.assertIn("exceeds cap", str(ctx.exception))

    def test_export_library_count_matches_the_runtime_loader_limit(self) -> None:
        # The runtime HLE sources are read only through tools/hle_sources.py (test_hle_sources).
        loader = hle_sources.function_text("unsigned register_prx_exports(")
        match = re.search(r"\bcount\s*>\s*(\d+)", loader)
        assert match is not None, "runtime export count cap was not found"
        runtime_cap = int(match.group(1))
        exports: list[tuple[str | None, int, list[int], list[int]]] = [
            ("SyntheticLarge", 0x4000, list(range(runtime_cap + 1)), [])
        ]
        with self.assertRaises(ImportTableError):
            parse_export_table(build_module_elf(exports))
        self.assertEqual(psp_import_table.MAX_EXPORTS_PER_LIB, runtime_cap)


class InterleavedImportTests(unittest.TestCase):
    """The interleaved stub-table shape (35 of 51 slots) this model was
    written for: overlapping window runs plus trailing slots no window claims.

    Attribution expectations come from the loader contract: slots pair with
    NIDs globally by position, the last window reaching a position owns its
    library label, and positions outside every window are never patched (they
    stay visible as UNATTRIBUTED_LIBRARY instead of being dropped).
    """

    # Sectioned fixture: the .sceStub.text/.rodata.sceNid sections bound all
    # 51 positions, so every slot is emitted; 16 slots are unattributed.
    def test_sectioned_pairing_recovers_all_positions(self) -> None:
        table = parse_import_table(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS))
        self.assertEqual(len(table.funcs), 51)
        stub_base = table.funcs[0].stub_addr
        for i, f in enumerate(table.funcs):
            self.assertEqual(f.stub_addr, stub_base + i * 8, f"slot {i} stub address")
            self.assertEqual(f.nid, INTERLEAVED_NIDS[i], f"slot {i} NID")
        self.assertEqual(table.libraries, [name for name, _f, _c in INTERLEAVED_SHAPE])

    def test_sectioned_attribution_matches_last_claimer_wins(self) -> None:
        table = parse_import_table(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS))
        got = [f.library for f in table.funcs]
        expected = (
            ["sceDisplay"] * 2
            + ["sceGe_user"]
            + ["IoFileMgrForUser"] * 4
            + ["ModuleMgrForUser"]
            + ["ThreadManForUser"] * 3
            + ["LoadExecForUser"]
            + ["StdioForKernel"]
            + ["SysclibForKernel"] * 2
            + ["sceUtility"]
            + ["sceNetInet"] * 4
            + ["ThreadManForUser"] * 6   # positions 20-25: only the ThreadMan run reaches them
            + [UNATTRIBUTED_LIBRARY]    # position 26: no window claims it
            + ["Kernel_Library"] * 2
            + ["StdioForUser"] * 3
            + ["SysMemUserForUser"] * 4
            + [UNATTRIBUTED_LIBRARY] * 15  # positions 36-50
        )
        self.assertEqual(got, expected)

    def test_findings_describe_the_35_of_51_shape(self) -> None:
        table = parse_import_table(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS))
        self.assertEqual(
            table.findings,
            [
                "stub slots not covered by any library window: 16 positions "
                "[26, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50]",
                "stub slots claimed by multiple library windows: 13 positions "
                "[7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19]",
            ],
        )

    def test_sectionless_fallback_covers_only_claimed_runs(self) -> None:
        """Without section headers the pairing regions come from the window
        runs, so positions outside every run are invisible (the loader's own
        view): 36 region slots, position 26 unattributed, 36-50 absent."""
        table = parse_import_table(
            build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS, sectionless=True)
        )
        self.assertEqual(len(table.funcs), 36)
        for i, f in enumerate(table.funcs):
            self.assertEqual(f.nid, INTERLEAVED_NIDS[i])
        self.assertEqual(table.funcs[26].library, UNATTRIBUTED_LIBRARY)
        self.assertEqual(
            table.findings,
            [
                "stub slots not covered by any library window: 1 positions [26]",
                "stub slots claimed by multiple library windows: 13 positions "
                "[7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19]",
            ],
        )

    def test_interleaved_parse_is_deterministic(self) -> None:
        a = parse_import_table(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS))
        b = parse_import_table(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS))
        self.assertEqual(a.funcs, b.funcs)
        self.assertEqual(a.findings, b.findings)
        self.assertEqual(a.libraries, b.libraries)

    def test_nid_region_mismatch_fails_closed(self) -> None:
        # The NID section outlives the stub section by one word, and this shape
        # leaves 15 stub slots after the windows unclaimed. Those slots have no
        # NID, so the sectioned input is refused. Without sections the extra slot
        # is a variable-only window whose variable-stub table is null.
        cases = (
            (False, "ANALYZER_IMPORT_REGIONS_MISMATCH", "stub slots after the import windows"),
            (True, None, "variable-stub table"),
        )
        for sectionless, code, fragment in cases:
            with self.subTest(sectionless=sectionless):
                blob = build_interleaved_import_elf(
                    INTERLEAVED_SHAPE, INTERLEAVED_NIDS,
                    sectionless=sectionless, corrupt="nid_region_mismatch",
                )
                with self.assertRaises(ImportTableError) as ctx:
                    parse_import_table(blob)
                self.assertIn(fragment, str(ctx.exception))
                if code is not None:
                    self.assertEqual(ctx.exception.code, code)

    def test_audit_report_surfaces_structural_findings(self) -> None:
        table = parse_import_table(build_interleaved_import_elf(INTERLEAVED_SHAPE, INTERLEAVED_NIDS))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST, findings=table.findings)
        self.assertEqual(report["findings"], table.findings)
        text = import_audit.render_text(report)
        self.assertIn("structural findings (interleaved stub table):", text)
        self.assertIn("not covered by any library window: 16", text)
        # A tiled table carries no structural findings.
        clean = parse_import_table(build_import_elf(MIXED_FIXTURE_LIBS))
        self.assertEqual(clean.findings, [])
        self.assertEqual(
            import_audit.classify_imports(clean.funcs, SYNTH_MANIFEST)["findings"], []
        )


class ClassifierTests(unittest.TestCase):
    def test_all_four_classes_and_missing(self) -> None:
        libs = [("SynthAlpha", [0x11111111, 0x22222222, 0x33333333, 0x44444444])]
        table = parse_import_table(build_import_elf(libs))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
        got = {r["nid"]: r["classification"] for r in report["imports"]}
        self.assertEqual(
            got,
            {
                "0x11111111": "dedicated",
                "0x22222222": "fake_success",
                "0x33333333": "controlled_unsupported",
                "0x44444444": "missing",
            },
        )
        self.assertEqual(report["summary"]["missing"], 1)
        self.assertEqual(report["imports"][0]["status"], "partial")

    def test_addresses_redacted_by_default(self) -> None:
        table = parse_import_table(build_import_elf(SIMPLE_LIBS))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
        for row in report["imports"]:
            self.assertNotIn("stub", row)
        text = import_audit.render_text(report)
        self.assertNotIn(f"0x{BASE_VADDR:08x}"[:6], text)

    def test_addresses_only_on_request(self) -> None:
        table = parse_import_table(build_import_elf(SIMPLE_LIBS))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST, with_addresses=True)
        self.assertTrue(all("stub" in row for row in report["imports"]))

    def test_findings_addresses_redacted_unless_requested(self) -> None:
        table = parse_import_table(build_import_elf(SIMPLE_LIBS))
        raw_findings = ["import run at 0x08901234: stub slots not covered by any library window: 1 positions [0]"]
        redacted = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST, findings=raw_findings)
        self.assertNotIn("0x08901234", redacted["findings"][0])
        self.assertIn("<redacted>", redacted["findings"][0])
        unredacted = import_audit.classify_imports(
            table.funcs, SYNTH_MANIFEST, with_addresses=True, findings=raw_findings
        )
        self.assertEqual(unredacted["findings"], raw_findings)

    def test_missing_import_falls_back_to_nid_corpus_name(self) -> None:
        # 0x005b5f20 is sceNpCommerce2GetProductInfoStart in tools/nid_corpus.json, not registered in SYNTH_MANIFEST.
        table = parse_import_table(build_import_elf([("sceNpCommerce2", [0x005B5F20])]))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
        self.assertEqual(report["imports"][0]["classification"], "missing")
        self.assertEqual(report["imports"][0]["name"], "sceNpCommerce2GetProductInfoStart")

    def test_unusable_nid_corpus_fails_visibly(self) -> None:
        """A missing or corrupt corpus is a named error, never an empty name map."""
        import contextlib
        import io
        import tempfile
        from unittest import mock

        import gen_nidnames

        table = parse_import_table(build_import_elf([("sceNpCommerce2", [0x005B5F20])]))
        with tempfile.TemporaryDirectory() as td:
            corrupt = Path(td) / "nid_corpus.json"
            corrupt.write_text("{not json", encoding="ascii")
            elf = Path(td) / "fixture.bin"
            elf.write_bytes(build_import_elf([("sceNpCommerce2", [0x005B5F20])]))
            manifest = Path(td) / "manifest.json"
            manifest.write_text(json.dumps(SYNTH_MANIFEST), encoding="ascii")
            for label, path in (("missing", Path(td) / "absent.json"), ("corrupt", corrupt)):
                with self.subTest(corpus=label), mock.patch.object(gen_nidnames, "CORPUS", path):
                    import_audit._corpus_nid_names.cache_clear()
                    try:
                        with self.assertRaises(import_audit.NidCorpusError):
                            import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
                        err = io.StringIO()
                        with contextlib.redirect_stderr(err):
                            rc = import_audit.main(["--elf", str(elf), "--manifest", str(manifest)])
                        self.assertEqual(rc, 1)
                        self.assertIn("import_audit: NID corpus unusable:", err.getvalue())
                    finally:
                        import_audit._corpus_nid_names.cache_clear()

    def test_cross_library_duplicate_nids_reported(self) -> None:
        table = parse_import_table(build_import_elf(MIXED_FIXTURE_LIBS))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
        self.assertEqual(
            report["cross_library_duplicate_nids"],
            [{"nid": "0x0badf00d", "libs": ["SynthLibA", "SynthLibB"]}],
        )

    def test_report_is_deterministic(self) -> None:
        def one() -> str:
            table = parse_import_table(build_import_elf(MIXED_FIXTURE_LIBS))
            report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
            returned: str = json.dumps(report, indent=2, sort_keys=True) + import_audit.render_text(report)
            return returned

        self.assertEqual(one(), one())

    def test_render_text_triage_section(self) -> None:
        table = parse_import_table(build_import_elf(MIXED_FIXTURE_LIBS))
        report = import_audit.classify_imports(table.funcs, SYNTH_MANIFEST)
        text = import_audit.render_text(report)
        self.assertIn("Triage:", text)
        self.assertIn("[missing]", text)


class CliTests(unittest.TestCase):
    def test_cli_round_trip_and_clean_malformed_failure(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            good = Path(td) / "fixture_good.bin"
            bad = Path(td) / "fixture_bad.bin"
            good.write_bytes(build_import_elf(MIXED_FIXTURE_LIBS))
            bad.write_bytes(build_import_elf(MIXED_FIXTURE_LIBS, corrupt="wrapped_nid_table"))
            out = Path(td) / "report.json"
            txt = Path(td) / "report.txt"
            rc = import_audit.main(
                ["--elf", str(good), "--out", str(out), "--text", str(txt)]
            )
            self.assertEqual(rc, 0)
            report = json.loads(out.read_text(encoding="ascii"))
            # The audit reports one entry per imported (library, NID) pair, so the
            # expected total comes from the fixture itself rather than a magic
            # number that has to be re-guessed whenever the fixture grows.
            self.assertEqual(
                report["summary"]["total"],
                sum(len(nids) for _, nids in MIXED_FIXTURE_LIBS),
            )
            self.assertIn("PSP import-coverage audit", txt.read_text(encoding="ascii"))
            self.assertEqual(import_audit.main(["--elf", str(bad), "--out", str(out)]), 1)
            self.assertEqual(import_audit.main(["--elf", str(Path(td) / "absent.bin")]), 1)

    def test_cli_refuses_oversized_file_before_reading(self) -> None:
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            big = Path(td) / "fixture_big.bin"
            big.write_bytes(build_import_elf(MIXED_FIXTURE_LIBS))
            old = psp_import_table.MAX_FILE_SIZE
            psp_import_table.MAX_FILE_SIZE = 64
            try:
                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    rc = import_audit.main(["--elf", str(big)])
            finally:
                psp_import_table.MAX_FILE_SIZE = old
            self.assertEqual(rc, 1)
            self.assertIn("refusing inputs over 64", err.getvalue())
            self.assertEqual(err.getvalue().count("\n"), 1, "one-line error only")

    def test_read_is_bounded_even_if_stat_lied(self) -> None:
        """The read itself never allocates past the cap, so a file that grows
        between stat() and read() is refused after at most cap+1 bytes."""
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "grown.bin"
            path.write_bytes(b"A" * 100)
            self.assertIsNone(import_audit._read_bounded(path, 64))
            self.assertEqual(import_audit._read_bounded(path, 100), b"A" * 100)
            self.assertEqual(import_audit._read_bounded(path, 1000), b"A" * 100)

    def test_cli_refuses_file_that_defeats_stat(self) -> None:
        """Force the bounded-read path by making stat under-report the size."""
        import contextlib
        import io
        import tempfile
        from unittest import mock

        with tempfile.TemporaryDirectory() as td:
            big = Path(td) / "grown.bin"
            big.write_bytes(build_import_elf(MIXED_FIXTURE_LIBS))
            old = psp_import_table.MAX_FILE_SIZE
            psp_import_table.MAX_FILE_SIZE = 64
            fake = mock.Mock()
            fake.st_size = 10  # stat says tiny; the actual file is larger
            try:
                err = io.StringIO()
                with mock.patch.object(Path, "stat", return_value=fake), contextlib.redirect_stderr(err):
                    rc = import_audit.main(["--elf", str(big)])
            finally:
                psp_import_table.MAX_FILE_SIZE = old
            self.assertEqual(rc, 1)
            self.assertIn("exceeds 64 bytes; refusing", err.getvalue())


class ManifestValidationTests(unittest.TestCase):
    def setUp(self) -> None:
        import copy

        self.manifest = copy.deepcopy(SYNTH_MANIFEST)

    def _check(self, manifest_obj, fragment: str, *, raw: str | None = None) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "manifest.json"
            path.write_text(raw if raw is not None else json.dumps(manifest_obj), encoding="ascii")
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            msg = str(ctx.exception)
            self.assertIn(fragment, msg)
            self.assertNotIn("\n", msg, "manifest errors must be one line")

    def test_valid_manifest_loads(self) -> None:
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "manifest.json"
            path.write_text(json.dumps(SYNTH_MANIFEST), encoding="ascii")
            self.assertEqual(len(import_audit.load_manifest(path)["registrations"]), 3)

    def test_unreadable_manifest(self) -> None:
        with self.assertRaises(import_audit.ManifestValidationError) as ctx:
            import_audit.load_manifest(Path("definitely-absent-manifest.json"))
        self.assertIn("cannot read", str(ctx.exception))

    def test_invalid_json(self) -> None:
        self._check(None, "not valid JSON", raw="{not json")

    def test_non_object_top_level(self) -> None:
        self._check([1, 2], "top level must be an object")

    def test_wrong_schema(self) -> None:
        self.manifest["schema"] = 99
        self._check(self.manifest, "schema 99")

    def test_missing_required_field(self) -> None:
        del self.manifest["registrations"][0]["handler"]
        self._check(self.manifest, "missing or non-string field 'handler'")

    def test_invalid_nid_string(self) -> None:
        self.manifest["registrations"][0]["nid"] = "0xZZ111111"
        self._check(self.manifest, "invalid NID")

    def test_invalid_classification(self) -> None:
        self.manifest["registrations"][0]["classification"] = "missing"
        self._check(self.manifest, "invalid classification")

    def test_invalid_status(self) -> None:
        self.manifest["registrations"][0]["status"] = "finished"
        self._check(self.manifest, "invalid status")

    def test_duplicate_nid(self) -> None:
        self.manifest["registrations"].append(dict(self.manifest["registrations"][0]))
        self._check(self.manifest, "duplicate NID")

    def test_empty_registrations(self) -> None:
        self.manifest["registrations"] = []
        self._check(self.manifest, "non-empty list")

    def test_cli_reports_invalid_manifest_as_one_line(self) -> None:
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            good = Path(td) / "fixture_good.bin"
            good.write_bytes(build_import_elf(MIXED_FIXTURE_LIBS))
            bad_manifest = Path(td) / "manifest.json"
            bad_manifest.write_text("{not json", encoding="ascii")
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = import_audit.main(["--elf", str(good), "--manifest", str(bad_manifest)])
            self.assertEqual(rc, 1)
            self.assertIn("import_audit: invalid manifest:", err.getvalue())

    def test_schema_constant_matches_generator(self) -> None:
        import hle_manifest

        self.assertEqual(import_audit.EXPECTED_MANIFEST_SCHEMA, hle_manifest.MANIFEST_SCHEMA)


class GateWiringTests(unittest.TestCase):
    def test_gate_passes_on_current_tree(self) -> None:
        self.assertEqual(import_audit_gate.main(), 0)
        classes = set(import_audit_gate.MIXED_EXPECTED.values())
        self.assertEqual(
            classes,
            {"dedicated", "fake_success", "controlled_unsupported", "missing"},
            "MIXED_EXPECTED must cover all four import classifications",
        )
        # Verify check_fixtures rejects a duplicate (lib, nid) emission:
        manifest = import_audit_gate.build_manifest()
        orig_classify = import_audit_gate.classify_imports

        def dup_classify(funcs, m, **kw):
            return orig_classify(list(funcs) + [funcs[0]], m, **kw)

        import_audit_gate.classify_imports = dup_classify
        try:
            with self.assertRaises(SystemExit):
                import_audit_gate.check_fixtures(manifest)
        finally:
            import_audit_gate.classify_imports = orig_classify

    def test_ci_runs_the_gate(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        self.assertIn("python tools/import_audit_gate.py", ci)

    def test_gate_detects_classification_downgrade(self) -> None:
        # A dedicated baseline entry degrading to fake_success must trip the
        # regression check even before the generic drift check reports it.
        manifest = {
            "registrations": [
                {"nid": "0x11111111", "name": "synthDedicated", "handler": "h_ok",
                 "origin": "static", "classification": "fake_success", "status": "stub"},
            ],
            "findings": [],
        }
        baseline = {
            "0x11111111": {"name": "synthDedicated", "handler": "h_Synth",
                           "classification": "dedicated", "status": "partial"},
        }
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "baseline.json"
            path.write_text(json.dumps(baseline), encoding="ascii")
            old = import_audit_gate.DEFAULT_BASELINE
            import_audit_gate.DEFAULT_BASELINE = path
            err = io.StringIO()
            try:
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
                    import_audit_gate.check_baseline(manifest)
            finally:
                import_audit_gate.DEFAULT_BASELINE = old
        self.assertIn("import-coverage regression", err.getvalue())
        self.assertIn("dedicated -> fake_success", err.getvalue())



class ImportAuditGapTestsC(unittest.TestCase):
    def _write_manifest(self, td, obj=None, raw=None):
        path = Path(td) / "manifest.json"
        text = raw if raw is not None else json.dumps(obj)
        path.write_text(text, encoding="ascii")
        return path

    def _synth_func(self, library, nid, stub=0x08800000):
        return psp_import_table.ImportedFunc(library, nid, stub)

    def _synth_manifest_copy(self):
        import copy
        return copy.deepcopy(SYNTH_MANIFEST)

    def test_corpus_json_error_is_named_refusal(self):
        import tempfile
        from unittest import mock
        import gen_nidnames
        with tempfile.TemporaryDirectory() as td:
            bad = Path(td) / "nid_corpus.json"
            bad.write_text("{not json", encoding="ascii")
            with mock.patch.object(gen_nidnames, "CORPUS", bad):
                import_audit._corpus_nid_names.cache_clear()
                try:
                    with self.assertRaises(import_audit.NidCorpusError) as ctx:
                        import_audit._corpus_nid_names()
                finally:
                    import_audit._corpus_nid_names.cache_clear()
            self.assertIn("nid_corpus.json is not valid JSON:", str(ctx.exception))
            self.assertNotIn("\n", str(ctx.exception))

    def test_corpus_unusable_error_is_named_refusal(self):
        import tempfile
        from unittest import mock
        import gen_nidnames
        with tempfile.TemporaryDirectory() as td:
            bad = Path(td) / "nid_corpus.json"
            bad_entry = {"class": "library-attributed", "name": "1bad", "library": "Synth", "nid": "0x11111111"}
            bad.write_text(json.dumps({"entries": [bad_entry]}), encoding="ascii")
            with mock.patch.object(gen_nidnames, "CORPUS", bad):
                import_audit._corpus_nid_names.cache_clear()
                try:
                    with self.assertRaises(import_audit.NidCorpusError) as ctx:
                        import_audit._corpus_nid_names()
                finally:
                    import_audit._corpus_nid_names.cache_clear()
            self.assertIn("nid_corpus.json is not a usable NID corpus:", str(ctx.exception))

    def test_manifest_non_ascii_is_named_refusal(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "manifest.json"
            path.write_bytes(b'{"schema": 1, "registrations": [], "note": "\xff"}')
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("is not ASCII JSON:", str(ctx.exception))

    def test_manifest_empty_field_is_refused(self):
        manifest = self._synth_manifest_copy()
        manifest["registrations"][0]["name"] = ""
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = self._write_manifest(td, manifest)
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("missing or non-string field 'name'", str(ctx.exception))

    def test_manifest_non_string_field_is_refused(self):
        manifest = self._synth_manifest_copy()
        manifest["registrations"][1]["handler"] = 7
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = self._write_manifest(td, manifest)
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("missing or non-string field 'handler'", str(ctx.exception))

    def test_manifest_missing_origin_is_refused(self):
        manifest = self._synth_manifest_copy()
        del manifest["registrations"][0]["origin"]
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = self._write_manifest(td, manifest)
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("missing or non-string field 'origin'", str(ctx.exception))

    def test_manifest_uppercase_nid_is_refused(self):
        manifest = self._synth_manifest_copy()
        manifest["registrations"][0]["nid"] = "0xABCDEF12"
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = self._write_manifest(td, manifest)
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("invalid NID '0xABCDEF12'", str(ctx.exception))
            self.assertIn("(want 0x + 8 lowercase hex)", str(ctx.exception))

    def test_manifest_long_nid_is_refused(self):
        manifest = self._synth_manifest_copy()
        manifest["registrations"][0]["nid"] = "0x111111111"
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = self._write_manifest(td, manifest)
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("invalid NID '0x111111111'", str(ctx.exception))

    def test_manifest_non_object_row_is_refused(self):
        manifest = self._synth_manifest_copy()
        manifest["registrations"][1] = ["not", "an", "object"]
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = self._write_manifest(td, manifest)
            with self.assertRaises(import_audit.ManifestValidationError) as ctx:
                import_audit.load_manifest(path)
            self.assertIn("registrations[1] is not an object", str(ctx.exception))

    def test_missing_import_handler_and_status_are_none(self):
        funcs = [self._synth_func("SynthAlpha", 0x44444444)]
        manifest = self._synth_manifest_copy()
        report = import_audit.classify_imports(funcs, manifest)
        row = report["imports"][0]
        self.assertIsNone(row["handler"])
        self.assertIsNone(row["status"])
        self.assertEqual(row["classification"], "missing")

    def test_registered_name_comes_from_manifest_not_corpus(self):
        from unittest import mock
        import hle_registry_meta as meta
        nid = 0x11111111
        funcs = [self._synth_func("SynthAlpha", nid)]
        manifest = self._synth_manifest_copy()
        with mock.patch.object(meta, "KNOWN_NID_NAMES", {nid: "synthKnownName"}):
            with mock.patch.object(import_audit, "_corpus_nid_names", return_value={nid: "synthCorpusName"}):
                report = import_audit.classify_imports(funcs, manifest)
        self.assertEqual(report["imports"][0]["name"], "synthDedicated")

    def test_known_name_beats_corpus_name_for_missing(self):
        from unittest import mock
        import hle_registry_meta as meta
        nid = 0x44444444
        corpus_names = {nid: "synthCorpusName"}
        known = {nid: "synthKnownName"}
        funcs = [self._synth_func("SynthAlpha", nid)]
        manifest = self._synth_manifest_copy()
        with mock.patch.object(meta, "KNOWN_NID_NAMES", known):
            with mock.patch.object(import_audit, "_corpus_nid_names", return_value=corpus_names):
                report = import_audit.classify_imports(funcs, manifest)
        self.assertEqual(report["imports"][0]["name"], "synthKnownName")

    def test_rows_sorted_by_library_then_nid(self):
        funcs = [
            self._synth_func("SynthBeta", 0x00000003),
            self._synth_func("SynthAlpha", 0x22222222),
            self._synth_func("SynthAlpha", 0x11111111),
        ]
        manifest = self._synth_manifest_copy()
        report = import_audit.classify_imports(funcs, manifest)
        order = [(r["lib"], r["nid"]) for r in report["imports"]]
        expected = [("SynthAlpha", "0x11111111"), ("SynthAlpha", "0x22222222")]
        expected.append(("SynthBeta", "0x00000003"))
        self.assertEqual(order, expected)

    def test_libraries_sorted_by_name(self):
        funcs = [
            self._synth_func("SynthBeta", 0x33333333),
            self._synth_func("SynthAlpha", 0x11111111),
        ]
        manifest = self._synth_manifest_copy()
        report = import_audit.classify_imports(funcs, manifest)
        self.assertEqual([lib["name"] for lib in report["libraries"]], ["SynthAlpha", "SynthBeta"])

    def test_findings_redacts_every_address(self):
        funcs = [self._synth_func("SynthAlpha", 0x11111111)]
        manifest = self._synth_manifest_copy()
        findings = ["run at 0x08901234 then 0x08905678 uncovered"]
        report = import_audit.classify_imports(funcs, manifest, findings=findings)
        self.assertEqual(report["findings"], ["run at <redacted> then <redacted> uncovered"])

    def test_render_text_lists_duplicate_nids(self):
        funcs = [
            self._synth_func("SynthLibA", 0x0BADF00D),
            self._synth_func("SynthLibB", 0x0BADF00D),
        ]
        manifest = self._synth_manifest_copy()
        report = import_audit.classify_imports(funcs, manifest)
        text = import_audit.render_text(report)
        self.assertIn("duplicate NIDs imported by multiple libraries:", text)
        self.assertIn("0x0badf00d: SynthLibA, SynthLibB", text)

    def test_render_text_triages_fake_success(self):
        funcs = [self._synth_func("SynthAlpha", 0x22222222)]
        manifest = self._synth_manifest_copy()
        report = import_audit.classify_imports(funcs, manifest)
        text = import_audit.render_text(report)
        self.assertIn("[fake_success] SynthAlpha 0x22222222 synthFake", text)

    def test_render_text_unknown_name_label(self):
        report = {
            "summary": {"total": 1, "libraries": 1, "dedicated": 0,
                        "controlled_unsupported": 0, "fake_success": 0, "missing": 1},
            "libraries": [{"name": "SynthAlpha", "total": 1, "dedicated": 0,
                           "controlled_unsupported": 0, "fake_success": 0, "missing": 1}],
            "imports": [{"lib": "SynthAlpha", "nid": "0x44444444", "name": None,
                         "classification": "missing", "handler": None, "status": None}],
            "cross_library_duplicate_nids": [],
            "findings": [],
        }
        text = import_audit.render_text(report)
        self.assertIn("[missing] SynthAlpha 0x44444444 (unknown name)", text)

    def test_dump_writes_sorted_json_with_trailing_newline(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "nested" / "report.json"
            import_audit._dump({"b": 1, "a": 2}, path)
            text = path.read_text(encoding="ascii")
            self.assertTrue(text.endswith("\n"))
            self.assertLess(text.index('"a"'), text.index('"b"'))

    def test_main_prints_stdout_report_without_out_files(self):
        import contextlib
        import io
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "fixture.bin"
            elf.write_bytes(build_import_elf(SIMPLE_LIBS))
            manifest_path = Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(SYNTH_MANIFEST), encoding="ascii")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = import_audit.main(["--elf", str(elf), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 0)
            self.assertIn("PSP import-coverage audit", out.getvalue())

    def test_main_summary_line_with_out_file(self):
        import contextlib
        import io
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "fixture.bin"
            elf.write_bytes(build_import_elf(SIMPLE_LIBS))
            out_json = Path(td) / "report.json"
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = import_audit.main(["--elf", str(elf), "--out", str(out_json)])
            self.assertEqual(rc, 0)
            self.assertIn("import_audit: 3 imports |", out.getvalue())
            self.assertTrue(out_json.exists())

    def test_main_with_addresses_flag_adds_stub(self):
        import contextlib
        import io
        import tempfile
        table = parse_import_table(build_import_elf(SIMPLE_LIBS))
        expected_stub = f"0x{table.funcs[0].stub_addr:08x}"
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "fixture.bin"
            elf.write_bytes(build_import_elf(SIMPLE_LIBS))
            out_json = Path(td) / "report.json"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = import_audit.main(["--elf", str(elf), "--out", str(out_json), "--with-addresses"])
            self.assertEqual(rc, 0)
            report = json.loads(out_json.read_text(encoding="ascii"))
            self.assertIn("stub", report["imports"][0])
            # After sorting by (lib, nid), first row is SynthAlpha 0x11111111.
            self.assertEqual(report["imports"][0]["stub"], expected_stub)

    def test_main_unreadable_elf_read_path_returns_one(self):
        import contextlib
        import io
        import tempfile
        from unittest import mock
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "fixture.bin"
            elf.write_bytes(build_import_elf(SIMPLE_LIBS))
            manifest_path = Path(td) / "manifest.json"
            manifest_path.write_text(json.dumps(SYNTH_MANIFEST), encoding="ascii")
            err = io.StringIO()
            import import_audit as audit_module
            failing = mock.patch.object(
                audit_module, "_read_bounded",
                side_effect=OSError("synthetic read failure"),
            )
            with failing, contextlib.redirect_stderr(err):
                rc = import_audit.main(["--elf", str(elf), "--manifest", str(manifest_path)])
            self.assertEqual(rc, 1)
            self.assertIn("import_audit: cannot read", err.getvalue())

    def test_main_manifest_build_failure_returns_one(self):
        import contextlib
        import io
        import tempfile
        from unittest import mock
        import hle_manifest
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "fixture.bin"
            elf.write_bytes(build_import_elf(SIMPLE_LIBS))
            err = io.StringIO()
            builder = mock.patch.object(
                hle_manifest, "build_manifest",
                side_effect=hle_manifest.ManifestError("synthetic manifest failure"),
            )
            with builder, contextlib.redirect_stderr(err):
                rc = import_audit.main(["--elf", str(elf)])
            self.assertEqual(rc, 1)
            self.assertIn("import_audit:", err.getvalue())
            self.assertIn("synthetic manifest failure", err.getvalue())

    def test_main_exact_cap_size_is_accepted_by_stat_check(self):
        import contextlib
        import io
        import tempfile
        from unittest import mock
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "fixture.bin"
            blob = build_import_elf(SIMPLE_LIBS)
            elf.write_bytes(blob)
            old = psp_import_table.MAX_FILE_SIZE
            psp_import_table.MAX_FILE_SIZE = len(blob)
            fake = mock.Mock()
            fake.st_size = len(blob)
            try:
                out = io.StringIO()
                stator = mock.patch.object(Path, "stat", return_value=fake)
                with stator, contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                    rc = import_audit.main(["--elf", str(elf)])
            finally:
                psp_import_table.MAX_FILE_SIZE = old
            self.assertEqual(rc, 0)
            self.assertIn("PSP import-coverage audit", out.getvalue())


if __name__ == "__main__":
    unittest.main()
