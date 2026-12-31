# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for tools/verification_ledger.py, the HLE and VFPU evidence-class ledger."""

from __future__ import annotations

import json
from pathlib import Path
import shutil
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

    def test_offline_imports_have_evidence_or_a_named_stop(self) -> None:
        page = ledger_mod.render_markdown(self.ledger)
        names = {e["name"] for e in json.loads((ROOT / "tools/nid_corpus.json").read_text())["entries"]}
        registered = {r["name"] for r in self.ledger["hle"]}
        self.assertFalse(registered.intersection(ledger_mod.meta.OFFLINE_STOPS))
        for name in sorted(names):
            if name.startswith(("sceNet", "sceHttp", "sceSsl", "sceWlan")) and not name.startswith("sceNetAdhoc"):
                if name in registered:
                    self.assertRegex(page, rf"(?m)^\| `{name}` \| .+ \| .+ \|$", name)
                else:
                    self.assertRegex(page, rf"(?m)^\| `{name}` \| [^|\n]+ \|$", name)
        self.assertIn("tests/net/inet/errors.expected", page)
        self.assertIn("PSP #4323 case 205", page)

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

    def test_a_named_stop_alone_is_not_evidence(self) -> None:
        classes = {int(row["nid"], 16): row["class"] for row in self.ledger["hle"]}
        for nid in (0x9F9B46B9, 0x0ED48FE2, 0x2255551E, 0x7D1FBED3):
            self.assertEqual(classes[nid], "unverified", hex(nid))
        # sceRtcIsLeapYear stops for some years only: its other answers are tested.
        self.assertEqual(classes[0x42307A17], "synthetic")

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

    def test_the_underscored_lwmutex_alias_keeps_its_warning(self) -> None:
        # #4591 review finding 2: the alias NID has no test of its own, so the player still warns.
        rows = {r["nid"]: r for r in self.ledger["hle"]}
        self.assertEqual(rows["0x7cff8cf3"]["class"], "unverified")
        self.assertEqual(rows["0xbea46419"]["class"], "synthetic")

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


#: A synthetic selftest for the entry rules: each test function enters its NID a different way.
_CALLS_FIXTURE = """\
#define NID_CALL_ONLY 0x11111111u
#define NID_ASSERTED 0x22222222u
#define NID_STORED 0x33333333u
#define NID_HELPER 0x44444444u
#define NID_TABLE 0x55555555u
static int failures;
static void expect(int ok, const char *what) { if (!ok) failures++; (void)what; }
static void expect_word(uint32_t got, uint32_t want, const char *what) { expect(got == want, what); }
static uint32_t call(uint32_t nid) { CpuState cpu; return sr_syscall(&cpu, nid); }
static const uint32_t s_table[] = { NID_TABLE };
static void test_call_only(void) { call(NID_CALL_ONLY); }
static void test_message_only(void) { expect(1, call(NID_CALL_ONLY) ? "a" : "b"); }
static void test_table(void) { expect(s_table[0] == NID_TABLE, "the table holds the NID"); }
static void test_asserted(void) { expect(call(NID_ASSERTED) == 0u, "returns 0"); }
static void test_stored(void) { uint32_t r = call(NID_STORED); expect(r == 0u, "returns 0"); }
static void test_helper(void) { expect_word(call(NID_HELPER), 0u, "returns 0"); }
static void test_never_run(void) { expect(call(NID_TABLE) == 0u, "main never calls this"); }
int main(void) {
    test_call_only(); test_message_only(); test_table(); test_asserted(); test_stored(); test_helper();
    return failures != 0;
}
"""

#: Synthetic selftests that look asserted and are not (review of 5a6f7af3a).
_LOOKALIKE_FIXTURE = """\
#define NID_OVERWRITTEN 0x61111111u
#define NID_OTHER 0x62222222u
#define NID_DISCARDED 0x63333333u
#define NID_UNCALLED 0x64444444u
#define NID_INDEX0 0x65555555u
#define NID_INDEX1 0x66666666u
#define NID_LOOPED 0x67777777u
#define NID_CHECKED 0x68888888u
#define NID_CLOBBERED 0x69999999u
static int failures;
static void expect(int ok, const char *what) { if (!ok) failures++; (void)what; }
static uint32_t call(uint32_t nid) { CpuState cpu; return sr_syscall(&cpu, nid); }
static uint32_t discard(uint32_t nid) { CpuState cpu; (void)sr_syscall(&cpu, nid); return 0u; }
static uint32_t keep(uint32_t nid) { CpuState cpu; uint32_t r = sr_syscall(&cpu, nid); return r; }
static uint32_t clobber(uint32_t nid) { CpuState cpu; uint32_t r = sr_syscall(&cpu, nid); r = 0u; return r; }
static const uint32_t s_ids[] = { NID_INDEX0, NID_INDEX1 };
static const uint32_t s_loop[] = { NID_LOOPED };
static void test_overwritten(void) { uint32_t r = call(NID_OVERWRITTEN); r = call(NID_OTHER); expect(r == 0u, "x"); }
static void test_discarded(void) { expect(discard(NID_DISCARDED) == 0u, "x"); }
static void test_uncalled(void) { expect(call(NID_UNCALLED) == 0u, "x"); }
static void test_const_index(void) { expect(call(s_ids[0]) == 0u, "x"); }
static void test_loop_index(void) { for (int i = 0; i < 1; i++) expect(call(s_loop[i]) == 0u, "x"); }
static void test_checked(void) { expect(keep(NID_CHECKED) == 0u, "x"); }
static void test_clobbered(void) { expect(clobber(NID_CLOBBERED) == 0u, "x"); }
int main(void) {
    (void)test_uncalled;
    test_overwritten(); test_discarded(); test_const_index(); test_loop_index(); test_checked(); test_clobbered();
    return failures != 0;
}
"""

#: A synthetic selftest that asserts the results of three runtime test entries.
_FORWARDERS_FIXTURE = """\
static int failures;
static void expect(int ok, const char *what) { if (!ok) failures++; (void)what; }
static void test_forwarders(void) {
    CpuState cpu;
    expect(sr_hle_test_sole(&cpu) == 0u, "sole");
    expect(sr_hle_test_shared(&cpu) == 0u, "shared");
    expect(sr_hle_test_logs(&cpu) == 0u, "logs");
}
int main(void) { test_forwarders(); return failures != 0; }
"""


class RegistrySelftestCitationTests(unittest.TestCase):
    """A `tests/native` citation earns `synthetic` only for a NID its test function enters in an
    asserted call, in a file a selftest target builds (#4591)."""

    VIDEOCODEC = "tests/native/videocodec_selftest.c"
    SET_MEMORY = ("0x745a7b7a", "h_VideocodecSetMemory")
    SAS_REV_PARAM = ("0x267a6dd2", "h_SasRevParam")
    FIXTURE = "tests/native/fixture_selftest.c"

    @staticmethod
    def _rows(routes: list[tuple[str, str]], evidence: dict[str, list[str]], native: Any = None) -> dict[str, dict]:
        """`routes` ((NID, handler) pairs) classified with `evidence` as the registry's notes."""
        chain = {
            "_manifest": {"registrations": [{"nid": nid, "subsystem": "kernel"} for nid, _ in routes]},
            "entries": [{
                "nid": nid, "canonical_name": f"sceExample_{nid}", "evidence_tier": "NOT_EVIDENCE",
                "exercised": {"conformance_cells": [], "hle_selftest_dispatch": False, "psp_oracle_probes": []},
                "registration": {"handler": handler, "classification": "implemented"},
            } for nid, handler in routes],
        }
        with mock.patch.object(ledger_mod.meta, "HANDLER_EVIDENCE", evidence):
            rows = ledger_mod.classify_hle(chain, {}, {}) if native is None else ledger_mod.classify_hle(chain, {}, {}, native)
        return {row["nid"]: row for row in rows}

    def _set_memory(self, citations: list[str]) -> dict:
        return self._rows([self.SET_MEMORY], {self.SET_MEMORY[1]: citations})[self.SET_MEMORY[0]]

    # The production videocodec selftest, read through the generator's default path.

    def test_a_function_that_asserts_the_nid_earns_synthetic(self) -> None:
        # test_context_words checks sceVideocodecSetMemory's return value and the context it leaves.
        citation = f"{self.VIDEOCODEC}:test_context_words"
        row = self._set_memory([citation])
        self.assertEqual((row["class"], row["basis"]), ("synthetic", f"registry evidence `{citation}`"))

    def test_a_registration_only_citation_earns_nothing(self) -> None:
        # Review of 4b84e89c6, finding 1: test_registration checks the names and the count the codec
        # module registers and enters no NID.
        row = self._set_memory([f"{self.VIDEOCODEC}:test_registration"])
        self.assertEqual((row["class"], row["basis"]), ("unverified", "no recorded evidence"))

    def test_an_unrelated_citation_earns_nothing(self) -> None:
        # Finding 1: a codec test cited for __sceSasRevParam, which no codec test enters.
        for function in ("test_registration", "test_context_words"):
            with self.subTest(function=function):
                rows = self._rows([self.SAS_REV_PARAM], {self.SAS_REV_PARAM[1]: [f"{self.VIDEOCODEC}:{function}"]})
                self.assertEqual(rows[self.SAS_REV_PARAM[0]]["class"], "unverified")

    def test_a_citation_that_names_no_function_earns_nothing(self) -> None:
        self.assertEqual(self._set_memory([self.VIDEOCODEC])["class"], "unverified")

    def test_a_citation_of_a_missing_native_selftest_earns_nothing(self) -> None:
        missing = "tests/native/no_such_selftest.c"
        self.assertFalse((ROOT / missing).exists())
        row = self._set_memory([missing + ":test_context_words"])
        self.assertEqual((row["class"], row["basis"]), ("unverified", "no recorded evidence"))

    def test_the_old_src_rt_location_earns_nothing(self) -> None:
        # The selftests left src/rt in 78fcae49a; a citation there names no file a build compiles.
        self.assertEqual(self._set_memory(["src/rt/videocodec_selftest.c:test_context_words"])["class"], "unverified")

    def test_a_test_of_one_nid_does_not_credit_another_nid_of_its_handler(self) -> None:
        # Finding 2: _sceKernelLockLwMutex (0x7cff8cf3) shares h_LockLwMutex with sceKernelLockLwMutex
        # (0xbea46419). test_lwmutex_hardware_codes asserts only the latter, and no registry rule
        # declares the two aliases.
        citation = "tests/native/hle_thread_selftest.c:test_lwmutex_hardware_codes"
        rows = self._rows([("0xbea46419", "h_LockLwMutex"), ("0x7cff8cf3", "h_LockLwMutex")],
                          {"h_LockLwMutex": [citation]})
        self.assertEqual(rows["0xbea46419"]["class"], "synthetic")
        self.assertEqual((rows["0x7cff8cf3"]["class"], rows["0x7cff8cf3"]["basis"]),
                         ("unverified", "no recorded evidence"))

    # The build rule.

    def test_an_unused_variable_is_not_a_build_rule(self) -> None:
        # Finding 3: the production build text with the videocodec-selftest rule replaced by a
        # variable that no rule reads.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for path in makefile_text.makefile_paths():
                copy = root / path.relative_to(ROOT)
                copy.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, copy)
            (root / self.VIDEOCODEC).parent.mkdir(parents=True)
            shutil.copyfile(ROOT / self.VIDEOCODEC, root / self.VIDEOCODEC)
            self.assertIn(self.VIDEOCODEC, ledger_mod.built_native_selftests(root))
            fragment = root / "mk" / "selftests.mk"
            lines = fragment.read_text(encoding="utf-8").split("\n")
            start = next(i for i, line in enumerate(lines) if line.startswith("videocodec-selftest:"))
            end = start + 1
            while end < len(lines) and lines[end].startswith("\t"):
                end += 1
            lines[start:end] = [f"UNUSED_SOURCE := {self.VIDEOCODEC}"]
            fragment.write_text("\n".join(lines), encoding="utf-8")
            self.assertNotIn(self.VIDEOCODEC, ledger_mod.built_native_selftests(root))

    def test_only_a_rule_a_selftest_target_reaches_builds_a_selftest(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tests" / "native").mkdir(parents=True)
            for name in ("direct", "var", "chain", "unused", "commented", "orphan", "norecipe"):
                (root / "tests" / "native" / f"{name}_selftest.c").write_text("int main(void) { return 0; }\n",
                                                                              encoding="utf-8")
            (root / "Makefile").write_text(
                "# tests/native/commented_selftest.c is named only in this comment\n"
                "UNUSED_SOURCE := tests/native/unused_selftest.c\n"
                "VAR_SOURCE := tests/native/var_selftest.c\n"
                "CHAIN_SOURCE := tests/native/chain_selftest.c\n"
                "CHAIN_OBJS = $(patsubst %.c,$(BUILD_DIR)/%.o,$(CHAIN_SOURCE))\n"
                "CHAIN_BIN := $(BUILD_DIR)/chain_selftest.exe\n"
                "direct-selftest:\n"
                "\t$(CC) -o $(BUILD_DIR)/direct_selftest.exe tests/native/direct_selftest.c\n"
                "\t$(BUILD_DIR)/direct_selftest.exe\n"
                "var-selftest:\n"
                "\t$(CC) -o $(BUILD_DIR)/var_selftest.exe $(VAR_SOURCE) && $(BUILD_DIR)/var_selftest.exe\n"
                "chain-selftest: chain-build\n"
                "\t$(CHAIN_BIN)\n"
                "chain-build: $(CHAIN_BIN)\n"
                "$(CHAIN_BIN): $(CHAIN_OBJS)\n"
                "\t$(CC) -o $@ $^\n"
                "orphan-build:\n"
                "\t$(CC) -o $(BUILD_DIR)/orphan_selftest.exe tests/native/orphan_selftest.c\n"
                "norecipe-selftest: tests/native/norecipe_selftest.c\n"
                "gone-selftest:\n"
                "\t$(CC) -o $(BUILD_DIR)/gone_selftest.exe tests/native/gone_selftest.c\n",
                encoding="utf-8",
            )
            built = ledger_mod.built_native_selftests(root)
        self.assertEqual(built, frozenset(f"tests/native/{name}_selftest.c" for name in ("direct", "var", "chain")))

    def test_every_cited_selftest_a_selftest_target_builds_is_read(self) -> None:
        # If the selftests move or their rules change shape, this fails until the reader follows them.
        built = ledger_mod.built_native_selftests()
        for path in ("tests/native/hle_thread_selftest.c", self.VIDEOCODEC, "tests/native/sched_selftest.c",
                     "tests/native/psmf_media_selftest.c"):
            with self.subTest(path=path):
                self.assertIn(path, built)
        # tools/test_sdkver_c.py compiles and runs this one; its own citation is the evidence.
        self.assertNotIn("tests/native/sdkver_selftest.c", built)

    # The entry rules, on synthetic selftests.

    def _fixture_native(self, source: str, sources: list[tuple[str, str]] | None = None) -> Any:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tests" / "native").mkdir(parents=True)
            (root / self.FIXTURE).write_text(source, encoding="utf-8")
            (root / "Makefile").write_text(
                f"fixture-selftest:\n\t$(CC) -o fixture.exe {self.FIXTURE}\n\t./fixture.exe\n", encoding="utf-8"
            )
            return ledger_mod.native_selftest_evidence(root, sources=sources or [], cited={self.FIXTURE})

    def test_only_an_asserted_call_enters_its_nid(self) -> None:
        native = self._fixture_native(_CALLS_FIXTURE)
        for function, nid, cls in (
            ("test_call_only", 0x11111111, "unverified"),
            ("test_message_only", 0x11111111, "unverified"),
            ("test_table", 0x55555555, "unverified"),
            ("test_never_run", 0x55555555, "unverified"),
            ("test_asserted", 0x22222222, "synthetic"),
            ("test_stored", 0x33333333, "synthetic"),
            ("test_helper", 0x44444444, "synthetic"),
        ):
            with self.subTest(function=function):
                key = f"0x{nid:08x}"
                rows = self._rows([(key, "h_fixture")], {"h_fixture": [f"{self.FIXTURE}:{function}"]}, native)
                self.assertEqual(rows[key]["class"], cls)

    def test_a_result_that_is_not_the_operations_earns_nothing(self) -> None:
        # Review of 5a6f7af3a: a result overwritten before the assertion, a dispatch helper that
        # drops the result, a test `main` only mentions, and a table index the reader cannot
        # resolve all passed as asserted. The constant index and the forwarding helper still do.
        native = self._fixture_native(_LOOKALIKE_FIXTURE)
        for function, nid, cls in (
            ("test_overwritten", 0x61111111, "unverified"),
            ("test_overwritten", 0x62222222, "synthetic"),
            ("test_discarded", 0x63333333, "unverified"),
            ("test_uncalled", 0x64444444, "unverified"),
            ("test_const_index", 0x65555555, "synthetic"),
            ("test_const_index", 0x66666666, "unverified"),
            ("test_loop_index", 0x67777777, "unverified"),
            ("test_checked", 0x68888888, "synthetic"),
            ("test_clobbered", 0x69999999, "unverified"),
        ):
            with self.subTest(function=function, nid=hex(nid)):
                key = f"0x{nid:08x}"
                rows = self._rows([(key, "h_fixture")], {"h_fixture": [f"{self.FIXTURE}:{function}"]}, native)
                self.assertEqual(rows[key]["class"], cls)

    def test_a_recipe_that_skips_the_compile_builds_nothing(self) -> None:
        # Review of 5a6f7af3a: the source is a prerequisite and the recipe only echoes.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tests" / "native").mkdir(parents=True)
            for name in ("skip", "echo", "build"):
                (root / "tests" / "native" / f"{name}_selftest.c").write_text("int main(void) { return 0; }\n",
                                                                              encoding="utf-8")
            (root / "Makefile").write_text(
                "COMPILE = $(CC) -o $@\n"
                "skip-selftest: tests/native/skip_selftest.c\n"
                "\t@echo SKIP compiler unavailable\n"
                "echo-selftest: tests/native/echo_selftest.c\n"
                "\t@echo SKIP gcc unavailable, not running $(CC)\n"
                "build-selftest: tests/native/build_selftest.c\n"
                "\t$(COMPILE) $<\n",
                encoding="utf-8",
            )
            built = ledger_mod.built_native_selftests(root)
        self.assertEqual(built, frozenset({"tests/native/build_selftest.c"}))

    def test_a_forwarder_counts_only_for_the_one_nid_of_its_handler(self) -> None:
        runtime = [("runtime_fixture.c",
                    "uint32_t sr_hle_test_sole(CpuState *s) { return h_Sole(s); }\n"
                    "uint32_t sr_hle_test_shared(CpuState *s) {\n    return h_Shared(s);\n}\n"
                    "uint32_t sr_hle_test_logs(CpuState *s) { note(s); return h_Logs(s); }\n")]
        native = self._fixture_native(_FORWARDERS_FIXTURE, runtime)
        citation = [f"{self.FIXTURE}:test_forwarders"]
        rows = self._rows(
            [("0x00000011", "h_Sole"), ("0x00000021", "h_Shared"), ("0x00000022", "h_Shared"), ("0x00000031", "h_Logs")],
            {"h_Sole": citation, "h_Shared": citation, "h_Logs": citation},
            native,
        )
        self.assertEqual({nid: row["class"] for nid, row in rows.items()}, {
            "0x00000011": "synthetic", "0x00000021": "unverified", "0x00000022": "unverified",
            "0x00000031": "unverified",
        })


if __name__ == "__main__":
    unittest.main()
