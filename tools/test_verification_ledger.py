# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for tools/verification_ledger.py, the HLE and VFPU evidence-class ledger."""

from __future__ import annotations

import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock
from typing import Any, ClassVar

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hle_manifest  # noqa: E402
import verification_ledger as ledger_mod  # noqa: E402
import hle_sources  # noqa: E402
import makefile_text  # noqa: E402

ROOT = ledger_mod.ROOT
FIVE = ("hardware-measured", "ppsspp-derived", "game-route", "synthetic", "unverified")


class LedgerTests(unittest.TestCase):
    ledger: ClassVar[dict[str, Any]]
    manifest: ClassVar[dict[str, Any]]
    sources: ClassVar[list[tuple[str, str]]]
    registered: ClassVar[set[str]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.ledger = ledger_mod.build_ledger()
        cls.manifest = hle_manifest.build_manifest()
        cls.sources = hle_manifest.runtime_hle_sources()
        cls.registered = {r["handler"] for r in cls.manifest["registrations"]}

    def test_every_unverified_vfpu_form_has_a_word_pattern_and_no_other_form_does(self) -> None:
        masks = self.ledger["vfpu_unverified_masks"]
        self.assertTrue(masks)
        unverified = {r["form_id"]: int(r["canonical_word"], 16) for r in self.ledger["vfpu"] if r["class"] == "unverified"}
        listed = {form for entry in masks for form in entry["forms"]}
        self.assertEqual(listed, set(unverified))
        for entry in masks:
            self.assertEqual(entry["match"] & ~entry["mask"], 0)
            for form in entry["forms"]:
                self.assertEqual(unverified[form] & entry["mask"], entry["match"], form)
        for row in self.ledger["vfpu"]:
            if row["class"] != "unverified":
                word = int(row["canonical_word"], 16)
                for entry in masks:
                    self.assertNotEqual(word & entry["mask"], entry["match"], row["form_id"])

    def test_committed_outputs_are_current(self) -> None:
        for path, text in (
            (ledger_mod.DOC, ledger_mod.render_markdown(self.ledger)),
            (ledger_mod.HEADER, ledger_mod.render_header(self.ledger)),
        ):
            with self.subTest(path=path.name):
                self.assertEqual(
                    path.read_bytes(),
                    text.encode("utf-8"),
                    f"{path.relative_to(ROOT).as_posix()} is stale; run python tools/regen_all.py",
                )

    def test_rendering_is_deterministic(self) -> None:
        again = ledger_mod.build_ledger()
        self.assertEqual(json.dumps(again, sort_keys=True), json.dumps(self.ledger, sort_keys=True))

    def test_every_class_is_one_of_the_five(self) -> None:
        self.assertEqual(ledger_mod.CLASSES, FIVE)
        for row in (*self.ledger["hle"], *self.ledger["vfpu"]):
            self.assertIn(row["class"], FIVE, row)
        for side in ("hle", "vfpu"):
            self.assertEqual(tuple(self.ledger["summary"][side]), FIVE)
            self.assertEqual(sum(self.ledger["summary"][side].values()), len(self.ledger[side]))

    def test_every_registration_has_exactly_one_row(self) -> None:
        nids = [r["nid"] for r in self.ledger["hle"]]
        self.assertEqual(len(nids), len(set(nids)))
        self.assertEqual(set(nids), {r["nid"] for r in self.manifest["registrations"]})

    def test_generic_success_handlers_stay_unverified(self) -> None:
        fake = {r["nid"] for r in self.manifest["registrations"] if r["classification"] == "fake_success"}
        self.assertTrue(fake)
        for row in self.ledger["hle"]:
            if row["nid"] in fake:
                self.assertEqual(row["class"], "unverified", row)

    def test_game_route_has_no_public_source(self) -> None:
        self.assertEqual(self.ledger["summary"]["hle"]["game-route"], 0)
        self.assertEqual(self.ledger["summary"]["vfpu"]["game-route"], 0)

    def test_header_lists_exactly_the_unverified_nids_sorted(self) -> None:
        text = ledger_mod.HEADER.read_text(encoding="utf-8")
        body = text.split("sr_hle_unverified_nids[", 1)[1].split("};", 1)[0]  # the NID table only
        listed = [int(tok[:-2], 16) for tok in body.split() if tok.startswith("0x") and tok.endswith("u,")]
        expected = sorted(int(r["nid"], 16) for r in self.ledger["hle"] if r["class"] == "unverified")
        self.assertEqual(listed, expected)
        self.assertIn(f"#define SR_HLE_UNVERIFIED_NID_COUNT {len(expected)}u", text)

    def test_vfpu_rows_cover_every_executed_census_form(self) -> None:
        refused = self.ledger["summary"]["vfpu_refused_forms"]
        self.assertGreater(refused, 0)
        dispositions = {r["disposition"] for r in self.ledger["vfpu"]}
        self.assertFalse(dispositions & ledger_mod.VFPU_REFUSED_DISPOSITIONS)

    # Curated tables: each validates against the live sources in both directions.

    def test_ppsspp_exclusions_validate(self) -> None:
        mentions = ledger_mod.ppsspp_handler_comments(self.sources)
        ledger_mod.validate_ppsspp_exclusions(self.registered, mentions)
        for handler in ledger_mod.PPSSPP_MENTIONS_NOT_A_SOURCE:
            self.assertIn(handler, self.registered)
            self.assertIn(handler, mentions)

    def test_ppsspp_exclusion_for_an_unknown_handler_fails(self) -> None:
        mentions = ledger_mod.ppsspp_handler_comments(self.sources)
        with self.assertRaisesRegex(ledger_mod.LedgerError, "no registration routes to"):
            ledger_mod.validate_ppsspp_exclusions(self.registered, mentions, {"h_NoSuchHandler": "reason"})

    def test_stale_ppsspp_exclusion_fails(self) -> None:
        mentions = ledger_mod.ppsspp_handler_comments(self.sources)
        quiet = sorted(self.registered - set(mentions))[0]
        with self.assertRaisesRegex(ledger_mod.LedgerError, "stale"):
            ledger_mod.validate_ppsspp_exclusions(self.registered, mentions, {quiet: "reason"})

    def test_ppsspp_blocks_cover_only_their_family(self) -> None:
        covered = ledger_mod.ppsspp_block_handlers(self.sources, self.registered)
        prefixes = tuple(b["prefix"] for b in ledger_mod.PPSSPP_BLOCKS)
        self.assertTrue(covered)
        for handler in covered:
            self.assertTrue(handler.startswith(prefixes), handler)
            self.assertIn(handler, self.registered)

    def test_ppsspp_block_with_a_missing_anchor_fails(self) -> None:
        block = ({"anchor": "no such comment text anywhere", "prefix": "h_Mp3", "reason": "r"},)
        with self.assertRaisesRegex(ledger_mod.LedgerError, "exactly once"):
            ledger_mod.ppsspp_block_handlers(self.sources, self.registered, block)

    def test_ppsspp_block_that_covers_no_registered_handler_fails(self) -> None:
        anchor = ledger_mod.PPSSPP_BLOCKS[0]["anchor"]
        block = ({"anchor": anchor, "prefix": "h_NoSuchFamily", "reason": "r"},)
        with self.assertRaisesRegex(ledger_mod.LedgerError, "covers no registered"):
            ledger_mod.ppsspp_block_handlers(self.sources, self.registered, block)

    def test_vfpu_measured_selftests_validate(self) -> None:
        import vfpu_coverage_report

        census = vfpu_coverage_report.build_census()
        tests = {t for r in census["rows"] for t in r["differential_tests"]}
        oracle = json.loads(hle_manifest.PSP_ORACLE_MANIFEST.read_text(encoding="utf-8"))
        ledger_mod.validate_vfpu_measured_selftests(tests, oracle)
        with self.assertRaisesRegex(ledger_mod.LedgerError, "no census row lists"):
            ledger_mod.validate_vfpu_measured_selftests(
                tests,
                oracle,
                {"vfpu-interp-selftest:no_such_check": {"oracle_id": "PSP-VFPU-FORMS-001", "reason": "r"}},
            )
        not_measured = next(t["id"] for t in oracle["tests"] if t.get("hardware_evidence") != "MEASURED")
        some_test = next(iter(ledger_mod.VFPU_MEASURED_SELFTESTS))
        with self.assertRaisesRegex(ledger_mod.LedgerError, "not a MEASURED row"):
            ledger_mod.validate_vfpu_measured_selftests(
                tests, oracle, {some_test: {"oracle_id": not_measured, "reason": "r"}}
            )

    def test_ppsspp_kernel_section_is_found_and_fails_closed(self) -> None:
        text = ledger_mod.RECOMP_C.read_text(encoding="utf-8")
        kernels = ledger_mod.ppsspp_vfpu_kernels(text)
        self.assertIn("sr_vfpu_sin", kernels)
        with self.assertRaises(ledger_mod.LedgerError):
            ledger_mod.ppsspp_vfpu_kernels(text.replace(ledger_mod.VFPU_PPSSPP_KERNEL_SECTION, "renamed"))

    def test_a_handler_defined_across_lines_is_credited_like_the_manifest_sees_it(self) -> None:
        raw = (
            "/* PPSSPP-derived: a handler whose signature wraps. */\n"
            "uint32_t h_SyntheticWrapped(\n"
            "    CpuState *s) {\n"
            "    return 0;\n"
            "}\n"
        )
        self.assertIn("h_SyntheticWrapped", hle_manifest._handler_bodies(hle_manifest.active_source(raw)))
        self.assertEqual(
            ledger_mod.ppsspp_handler_comments([("src/rt/synthetic.c", raw)]),
            {"h_SyntheticWrapped": {"src/rt/synthetic.c"}},
        )

    def test_unbalanced_handler_body_is_refused(self) -> None:
        raw = "uint32_t h_SyntheticOpen(CpuState *s) {\n    if (s) {\n"
        with self.assertRaisesRegex(ledger_mod.LedgerError, "unbalanced handler body"):
            ledger_mod.ppsspp_handler_comments([("src/rt/synthetic.c", raw)])

    def test_unverified_masks_compile_the_decoder_probe_twice_in_all(self) -> None:
        # Every unverified form's bit flips share one classify_words call and every form's
        # samples a second, so the probe is not recompiled per form.
        from unittest import mock

        import vfpu_coverage_report as census_mod

        real = census_mod.classify_words
        calls: list[frozenset[int]] = []

        def counting(words, **kwargs):
            words = list(words)
            calls.append(frozenset(words))
            return real(words, **kwargs)

        with mock.patch.object(census_mod, "classify_words", counting):
            masks = ledger_mod.vfpu_unverified_masks(self.ledger["vfpu"])
        self.assertEqual(masks, self.ledger["vfpu_unverified_masks"])
        systematic = frozenset(census_mod.systematic_words())
        probes = [words for words in calls if words != systematic]
        self.assertLessEqual(len(probes), 2, [len(words) for words in probes])


class RuntimeLogTests(unittest.TestCase):
    def test_host_tested_with_no_recorded_host_test_fails(self) -> None:
        # The evidence chain says HOST_TESTED but names no conformance cell or selftest dispatch.
        chain = {
            "_manifest": {"registrations": [{"nid": "0x00000001", "subsystem": "kernel"}]},
            "entries": [{
                "nid": "0x00000001", "canonical_name": "sceExample", "evidence_tier": "HOST_TESTED",
                "exercised": {"conformance_cells": [], "hle_selftest_dispatch": False, "psp_oracle_probes": []},
                "registration": {"handler": "h_example_not_registered", "classification": "implemented"},
            }],
        }
        with self.assertRaisesRegex(ledger_mod.LedgerError, "HOST_TESTED with no conformance cell"):
            ledger_mod.classify_hle(chain, {}, {})

    @staticmethod
    def _chain(cells) -> dict:
        return {
            "_manifest": {"registrations": [{"nid": "0x00000001", "subsystem": "kernel"}]},
            "entries": [{
                "nid": "0x00000001", "canonical_name": "sceExample", "evidence_tier": "HOST_TESTED",
                "exercised": {"conformance_cells": [], "hle_selftest_dispatch": True,
                              "psp_oracle_probes": [], "psp_oracle_cells": cells},
                "registration": {"handler": "h_example_not_registered", "classification": "implemented"},
            }],
        }

    def test_a_measured_cell_names_the_cell_and_keeps_the_function_class(self) -> None:
        cell = {"oracle_id": "PSP-X-001", "case": "x-basic", "api": "sceExample",
                "call": "sceExample(0)", "cell": "mode 0 from a user thread"}
        row = ledger_mod.classify_hle(self._chain([cell]), {}, {})[0]
        self.assertEqual(row["class"], "synthetic")
        self.assertEqual(row["basis"], "HLE selftest dispatch; PSP-measured cells only: `sceExample(0)` "
                         "mode 0 from a user thread (PSP-X-001 `x-basic`)")
        plain = ledger_mod.classify_hle(self._chain([]), {}, {})[0]
        self.assertEqual(plain["basis"], "HLE selftest dispatch")

    def test_the_hold_mode_row_names_its_measured_cell(self) -> None:
        row = next(r for r in ledger_mod.build_ledger()["hle"] if r["name"] == "sceDisplaySetHoldMode")
        self.assertNotEqual(row["class"], "hardware-measured")
        self.assertIn("`sceDisplaySetHoldMode(0)` mode 0 from a user thread "
                      "(PSP-KERNEL-MISC-001 `display-basic`)", row["basis"])

    def test_the_unlinked_note_marker_is_a_readable_phrase_never_a_bare_note(self) -> None:
        table = ledger_mod.render_markdown(ledger_mod.build_ledger())
        for line in table.splitlines():
            self.assertFalse(line.startswith("| `0x") and line.rstrip().endswith("; note |"),
                             f"dangling '; note' fragment: {line}")
        self.assertIn("; unlinked hardware note |", table)

    def test_a_linked_hardware_note_is_not_reported_as_unlinked(self) -> None:
        meta_notes = {"h_example_not_registered": ["docs/HARDWARE_ORACLE.md (PSP-X-001: x-basic): returns 0"]}
        cell = {"oracle_id": "PSP-X-001", "case": "x-basic", "api": "sceExample",
                "call": "sceExample(0)", "cell": "mode 0"}
        with mock.patch.object(ledger_mod.meta, "HANDLER_EVIDENCE", meta_notes):
            unlinked = ledger_mod.classify_hle(self._chain([]), {}, {})[0]
            linked = ledger_mod.classify_hle(self._chain([cell]), {}, {})[0]
        self.assertTrue(unlinked["unlinked_hardware_note"])
        self.assertFalse(linked["unlinked_hardware_note"])

    def test_census_tier_h_without_a_semantic_measurement_fails(self) -> None:
        census = {"rows": [{
            "compatibility_disposition": "supported", "differential_tests": [], "hardware_measured": [],
            "canonical_word": "0x60000000", "evidence_tier": "H",
        }]}
        with self.assertRaisesRegex(ledger_mod.LedgerError, "tier H with no semantic"):
            ledger_mod.classify_vfpu(census, ("no_such_kernel",))

    def test_an_unverified_form_with_no_visited_word_is_refused(self) -> None:
        rows = [
            {"form_id": "vfpu-32-c8000000-aaaaaaaaaaaa", "class": "unverified"},
            {"form_id": "vfpu-32-c8200000-aaaaaaaaaaaa", "class": "synthetic"},
        ]
        with self.assertRaisesRegex(ledger_mod.LedgerError, "no visited word"):
            ledger_mod.vfpu_unverified_masks(rows)

    def test_the_header_table_round_trips_through_codegens_reader(self) -> None:
        import tempfile

        import codegen

        fake = {
            "hle": [{"nid": "0x00000001", "class": "unverified"}],
            "vfpu_unverified_masks": [
                {"mask": 0xFFE0FE6F, "match": 0xC8000000, "forms": ["vfpu-32-a", "vfpu-32-b"]},
                {"mask": 0xFFFFFFFF, "match": 0xFC000000, "forms": ["vfpu-3f-c"]},
            ],
        }
        with tempfile.TemporaryDirectory() as tmp:
            header = Path(tmp) / "hle_evidence.h"
            header.write_text(ledger_mod.render_header(fake), encoding="utf-8")
            self.assertEqual(
                codegen.unverified_vfpu_patterns(str(header)),
                [
                    (0xFFE0FE6F, 0xC8000000, "lv.s [vfpu-32-a vfpu-32-b]"),
                    (0xFFFFFFFF, 0xFC000000, "VFPU opcode 0x3f [vfpu-3f-c]"),
                ],
            )

    def test_the_floor_and_the_build_log_unverified_vfpu_forms_from_the_generated_table(self) -> None:
        interp = (ROOT / "src" / "rt" / "guest_interp.c").read_text(encoding="utf-8")
        self.assertIn("VFPU: unverified: first use of %s", interp)
        self.assertIn("VFPU: unverified: translated code uses %s", interp)
        self.assertIn("sr_vfpu_note_unverified(opcode, pc);", interp)

    def test_dispatch_logs_unverified_nids_once_from_the_generated_table(self) -> None:
        source = hle_sources.text()
        self.assertIn('#include "hle_evidence.h"', source)
        self.assertIn("HLE: unverified: %s (NID 0x%08x) has no recorded evidence (docs/HLE_COVERAGE.md)", source)
        self.assertIn("hle_note_unverified(e);", source)


class RegistrySelftestCitationTests(unittest.TestCase):
    """A registry citation of a native selftest earns `synthetic` only where the selftests live and build (#4591)."""

    #: A citation that asserts what it covers: test_context_words checks sceVideocodecOpen's return
    #: value and the context words it writes, and mk/selftests.mk builds the file (videocodec-selftest).
    ASSERTING = "tests/native/videocodec_selftest.c:test_context_words"

    @staticmethod
    def _row(citations: list[str], built: frozenset[str] | None = None) -> dict:
        chain = {
            "_manifest": {"registrations": [{"nid": "0x00000001", "subsystem": "kernel"}]},
            "entries": [{
                "nid": "0x00000001", "canonical_name": "sceExample", "evidence_tier": "NOT_EVIDENCE",
                "exercised": {"conformance_cells": [], "hle_selftest_dispatch": False, "psp_oracle_probes": []},
                "registration": {"handler": "h_example_not_registered", "classification": "implemented"},
            }],
        }
        with mock.patch.object(ledger_mod.meta, "HANDLER_EVIDENCE", {"h_example_not_registered": citations}):
            if built is None:
                return ledger_mod.classify_hle(chain, {}, {})[0]
            return ledger_mod.classify_hle(chain, {}, {}, built)[0]

    def test_a_built_asserting_native_selftest_citation_earns_synthetic(self) -> None:
        row = self._row([self.ASSERTING])
        self.assertEqual(row["class"], "synthetic")
        self.assertEqual(row["basis"], f"registry evidence `{self.ASSERTING}`")

    def test_a_citation_of_a_missing_native_selftest_earns_nothing(self) -> None:
        missing = "tests/native/no_such_selftest.c"
        self.assertFalse((ROOT / missing).exists())
        row = self._row([missing + ":test_context_words"])
        self.assertEqual((row["class"], row["basis"]), ("unverified", "no recorded evidence"))

    def test_the_old_src_rt_location_earns_nothing(self) -> None:
        # The selftests left src/rt in 78fcae49a; a citation there names no file a build compiles.
        row = self._row(["src/rt/videocodec_selftest.c:test_context_words"])
        self.assertEqual(row["class"], "unverified")

    def test_only_a_selftest_a_build_rule_names_counts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tests" / "native").mkdir(parents=True)
            for name in ("built_selftest.c", "commented_selftest.c", "unbuilt_selftest.c"):
                (root / "tests" / "native" / name).write_text("int main(void) { return 0; }\n", encoding="utf-8")
            (root / "Makefile").write_text(
                "# tests/native/commented_selftest.c is named only in this comment\n"
                "built-selftest:\n"
                "\t$(CC) -o $(BUILD_DIR)/built_selftest.exe tests/native/built_selftest.c\n"
                "gone-selftest:\n"
                "\t$(CC) -o $(BUILD_DIR)/gone_selftest.exe tests/native/gone_selftest.c\n",
                encoding="utf-8",
            )
            built = ledger_mod.built_native_selftests(root)
        self.assertEqual(built, frozenset({"tests/native/built_selftest.c"}))
        for name, cls in (("built", "synthetic"), ("commented", "unverified"), ("unbuilt", "unverified"),
                          ("gone", "unverified")):
            with self.subTest(name=name):
                self.assertEqual(self._row([f"tests/native/{name}_selftest.c:test_x"], built)["class"], cls)

    def test_every_cited_selftest_a_build_rule_names_is_credited(self) -> None:
        # If the selftests move again, hle_manifest makes their citations follow them (a cited file
        # must exist), and this fails until the location rule follows them too.
        selftest = re.compile(r"(?<![\w./-])(?:[\w-]+/)+\w*selftest\w*\.c\b")
        build_text = "\n".join(line.split("#", 1)[0] for line in makefile_text.read_makefile().split("\n"))
        named = set(selftest.findall(build_text))
        cited = {
            match.group(0)
            for evidence in ledger_mod.meta.HANDLER_EVIDENCE.values()
            for citation in evidence
            if (match := selftest.match(citation)) and re.match(r"[:\s]|$", citation[match.end():])
        }
        built_and_cited = sorted(cited & named)
        self.assertIn("tests/native/hle_thread_selftest.c", built_and_cited)
        self.assertIn("tests/native/videocodec_selftest.c", built_and_cited)
        for path in built_and_cited:
            with self.subTest(path=path):
                self.assertEqual(self._row([path])["class"], "synthetic")


if __name__ == "__main__":
    unittest.main()
