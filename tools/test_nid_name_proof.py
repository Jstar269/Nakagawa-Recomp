#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the independent NID-name verifier.

The classifier decides what the project may honestly SAY about a table entry, so
its failure modes matter as much as its successes.  In particular it must not
over-match: calling a real export an "editorial alias" would understate the
table's factual content, and calling an unknown entry "verified" would overstate
its independence.
"""

from __future__ import annotations

import hashlib
from pathlib import Path
import sys
import unittest
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import nid_name_proof as proof


def make_header(pairs: list[tuple[int, str]]) -> str:
    body = "\n".join(f'    {{0x{nid:08x}u, "{name}"}},' for nid, name in pairs)
    return "static const SrNidName sr_nid_table[] = {\n" + body + "\n};\n"


class NidDerivationTest(unittest.TestCase):
    def test_rule_is_little_endian_sha1_prefix(self) -> None:
        name = "sceKernelSetCompiledSdkVersion"
        digest = hashlib.sha1(name.encode(), usedforsecurity=False).digest()
        self.assertEqual(proof.nid_of(name), int.from_bytes(digest[:4], "little"))

    def test_rule_is_not_big_endian(self) -> None:
        """Guards against a byte-order regression that would silently pass most
        entries only if the table were also regenerated wrongly."""
        name = "sceIoOpen"
        digest = hashlib.sha1(name.encode(), usedforsecurity=False).digest()
        self.assertNotEqual(proof.nid_of(name), int.from_bytes(digest[:4], "big"))

    def test_distinct_names_do_not_collide(self) -> None:
        names = ["sceIoOpen", "sceIoClose", "sceIoRead", "sceIoWrite"]
        self.assertEqual(len({proof.nid_of(n) for n in names}), len(names))


class ClassifierTest(unittest.TestCase):
    def test_verified_entry(self) -> None:
        name = "sceIoOpen"
        entries = proof.classify_all([(proof.nid_of(name), name)])
        self.assertEqual(entries[0].classification, "verified")

    def test_wrong_nid_for_real_name_is_unresolved_not_wrong(self) -> None:
        """A failed derivation must never be reported as a refutation."""
        entries = proof.classify_all([(0x12345678, "sceIoOpen")])
        self.assertEqual(entries[0].classification, "unresolved")
        self.assertIn("neither confirmed nor refuted", entries[0].rationale)

    def test_library_placeholder_is_recognised(self) -> None:
        entries = proof.classify_all([(0x043EBE3E, "sceUtility_043ebe3e")])
        self.assertEqual(entries[0].classification, "library-attributed-unknown-name")
        self.assertIn("sceUtility", entries[0].rationale)

    def test_placeholder_must_encode_its_own_nid(self) -> None:
        """A name that merely looks hex-suffixed is not a placeholder."""
        entries = proof.classify_all([(0x11111111, "sceUtility_043ebe3e")])
        self.assertNotEqual(
            entries[0].classification, "library-attributed-unknown-name"
        )

    def test_sentinel_nid_is_recognised(self) -> None:
        entries = proof.classify_all([(0xC0DE0001, "__UtilityFinishDialog")])
        self.assertEqual(entries[0].classification, "emulator-internal-sentinel")
        # Even when a name matches the <Library>_<8hex> placeholder pattern, a
        # sentinel-prefixed NID or leading '__' must classify as sentinel so
        # --emit-corpus never emits a stored entry that gen_nidnames refuses.
        for nid, name in ((0xC0DE1234, "sceFoo_c0de1234"), (0x12345678, "__sceFoo_12345678")):
            with self.subTest(nid=nid, name=name):
                got = proof.classify_all([(nid, name)])
                self.assertEqual(got[0].classification, "emulator-internal-sentinel")

    def test_emit_corpus_reports_dropped_sentinel_count_and_reproduces_tracked_corpus(self) -> None:
        import contextlib
        import io
        import json
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            hdr = Path(td) / "synth.h"
            out = Path(td) / "corpus.json"
            hdr.write_text(
                make_header([(proof.nid_of("sceIoOpen"), "sceIoOpen"), (0xDEAD0001, "sceUnknownExport")]),
                encoding="utf-8",
            )
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = proof.main(["--header", str(hdr), "--emit-corpus", str(out)])
            self.assertEqual(rc, 0)
            self.assertIn("dropped 1 sentinel", buf.getvalue())
            emitted = json.loads(out.read_text(encoding="utf-8"))
            self.assertIn("0 pspsdk-sourced", emitted["provenance"]["regeneration"])

        tracked = json.loads((ROOT / "tools" / "nid_corpus.json").read_text(encoding="utf-8"))
        pspsdk_names = {
            e["name"] for e in tracked["entries"] if e["class"] == "pspsdk-sourced"
        }
        shipped_entries = proof.classify_all(proof.parse_header(proof.DEFAULT_HEADER.read_text(encoding="utf-8")))
        rebuilt = proof.build_corpus(shipped_entries, pspsdk_names)
        self.assertEqual(rebuilt, tracked)

    def test_alias_requires_a_verified_base_in_the_same_table(self) -> None:
        base = "scePowerSetClockFrequency"
        alias = base + "350"
        with_base = proof.classify_all(
            [(proof.nid_of(base), base), (0xEBD177D6, alias)]
        )
        self.assertEqual(with_base[1].classification, "editorial-alias")

        # Same alias, but the base is absent: must not be claimed as an alias.
        without_base = proof.classify_all([(0xEBD177D6, alias)])
        self.assertEqual(without_base[0].classification, "unresolved")

    def test_alias_base_must_itself_be_verified(self) -> None:
        """An unverified base cannot license an alias claim about its suffix."""
        base = "scePowerSetClockFrequency"
        entries = proof.classify_all(
            [(0xDEADC0D1, base), (0xEBD177D6, base + "350")]
        )
        self.assertEqual(entries[1].classification, "unresolved")


class ShippedTableTest(unittest.TestCase):
    """Pins the classifier counts against the tracked corpus (`tools/nid_corpus.json`)."""
    entries: list[proof.Entry]
    report: dict[str, Any]

    @classmethod
    def setUpClass(cls) -> None:
        text = proof.DEFAULT_HEADER.read_text(encoding="utf-8")
        cls.entries = proof.classify_all(proof.parse_header(text))
        cls.report = proof.build_report(cls.entries)

    def test_every_entry_is_classified(self) -> None:
        self.assertEqual(
            sum(self.report["counts"].values()), self.report["total"]
        )
        for entry in self.entries:
            self.assertIn(entry.classification, proof.CLASSIFICATIONS)

    def test_measurement_matches_tracked_corpus(self) -> None:
        import json
        corpus = json.loads((ROOT / "tools" / "nid_corpus.json").read_text(encoding="utf-8"))
        corpus_counts = corpus["counts"]
        counts = self.report["counts"]
        self.assertEqual(self.report["total"], len(corpus["entries"]))
        self.assertEqual(
            counts["verified"],
            corpus_counts["pspsdk-sourced"] + corpus_counts["hash-verified"],
        )
        self.assertEqual(counts["library-attributed-unknown-name"], corpus_counts["library-attributed"])
        self.assertEqual(counts["editorial-alias"], corpus_counts["editorial-alias"])
        self.assertEqual(counts["unresolved"], corpus_counts["unresolved"])

    def test_no_sentinels_remain_in_the_shipped_table(self) -> None:
        """IND-1 step A removed the eight; the generator cannot reintroduce them."""
        self.assertEqual(self.report["counts"]["emulator-internal-sentinel"], 0)

    def test_real_double_underscore_exports_survive(self) -> None:
        """The PSP's sceSasCore library genuinely exports __sceSas* names.

        A bare "__ prefix means emulator-internal" rule would delete 33 real
        exports.  A hash-verified NID is proof of non-sentinel allocation, so
        these must classify as verified and never as sentinels.
        """
        double = [e for e in self.entries if e.name.startswith("__")]
        self.assertEqual(len(double), 33)
        for entry in double:
            self.assertEqual(
                entry.classification,
                "verified",
                f"{entry.name} must stay verified, not be culled as a sentinel",
            )

    def test_no_verified_entry_appears_in_the_findings_list(self) -> None:
        names = {e["name"] for e in self.report["entries"]}
        verified = {e.name for e in self.entries if e.classification == "verified"}
        self.assertEqual(names & verified, set())


class HeaderParsingTest(unittest.TestCase):
    def test_parse_header_skips_commented_rows_and_keeps_live_neighbors(self) -> None:
        header = r"""
            {0x00000001u, "First"}, // {0x00000002u, "LineComment"},
            /* Disabled rows:
               {0x00000003u, "BlockComment"},
            */ {0x00000004u, /* label */ "Second"},
            // Continued comment \
            {0x00000005u, "StillCommented"},
            {0x0000/**/0006u, "SplitToken"},
        """
        self.assertEqual(proof.parse_header(header), [(1, "First"), (4, "Second")])

    def test_parse_header_keeps_comment_markers_in_strings(self) -> None:
        pairs = [(1, "Name//Suffix"), (2, "Name/*Suffix*/")]
        self.assertEqual(proof.parse_header(make_header(pairs)), pairs)

    def test_parse_header_preserves_valid_rows_in_source_order(self) -> None:
        """Callers get table order even when hex case and C whitespace vary."""
        header = '    { 0x000000ABu,\t"SyntheticFirst" },\n{0x000000cdu , "SyntheticSecond"},\n'

        self.assertEqual(
            proof.parse_header(header),
            [(0xAB, "SyntheticFirst"), (0xCD, "SyntheticSecond")],
        )

    def test_parse_header_requires_eight_hex_digits(self) -> None:
        """A malformed generated row must not become a finding."""
        self.assertEqual(proof.parse_header('{0x1234567u, "SyntheticExport"},'), [])


class SyntheticClassificationTest(unittest.TestCase):
    def test_reserved_nid_prefixes_are_sentinels_without_name_hints(self) -> None:
        """Reserved numeric identifiers stay out of the corpus even without a private name."""
        for nid in (0x13370001, 0xC0DE0001, 0xDEAD0001, 0xBEEF0001, 0xFEED0001):
            with self.subTest(nid=nid):
                entry = proof.classify(nid, "SyntheticExport", set())
                self.assertEqual(entry.classification, "emulator-internal-sentinel")

    def test_classify_derives_verification_when_no_result_is_supplied(self) -> None:
        """A caller classifying a single pair can prove it directly from its name."""
        name = "SyntheticExport"
        entry = proof.classify(proof.nid_of(name), name, set())

        self.assertEqual(entry.classification, "verified")

    def test_classify_honors_explicit_negative_verification(self) -> None:
        """A caller's explicit negative result must not be replaced by a fresh hash check."""
        name = "SyntheticExport"
        entry = proof.classify(proof.nid_of(name), name, set(), is_verified=False)

        self.assertEqual(entry.classification, "unresolved")

    def test_classify_all_accepts_a_one_shot_iterator(self) -> None:
        """Streaming callers still get one result per row, including aliases before their base."""
        base = "SyntheticExport"
        alias = base + "350_660"
        entries = proof.classify_all(iter([(0x12345678, alias), (proof.nid_of(base), base)]))

        self.assertEqual(
            [(entry.name, entry.classification) for entry in entries],
            [(alias, "editorial-alias"), (base, "verified")],
        )

    def test_classify_all_verifies_each_nid_for_a_repeated_name(self) -> None:
        """One valid pairing cannot certify other NIDs listed under the same name."""
        name = "SyntheticExport"
        nid = proof.nid_of(name)
        entries = proof.classify_all([(nid, name), (nid ^ 1, name)])

        self.assertEqual(
            [(entry.nid, entry.classification) for entry in entries],
            [(nid, "verified"), (nid ^ 1, "unresolved")],
        )


class ReportAndCorpusTest(unittest.TestCase):
    def test_report_includes_fixed_width_nid_and_rationale_for_each_finding(self) -> None:
        """JSON consumers can identify a finding and understand why the name remains unproven."""
        name = "SyntheticExport"
        entry = proof.classify(0xAB, name, set())
        report = proof.build_report([entry])

        self.assertEqual(report["schema_version"], 1)
        self.assertEqual(
            report["entries"],
            [{
                "nid": "0x000000ab",
                "name": name,
                "classification": "unresolved",
                "rationale": entry.rationale,
            }],
        )

    def test_corpus_preserves_attribution_when_entries_omit_detail(self) -> None:
        """Generator input retains a known library or alias base even without explicit metadata."""
        entries = [
            proof.Entry(0xAB, "Synthetic_Library_000000AB", "library-attributed-unknown-name", ""),
            proof.Entry(0xCD, "SyntheticExport350_660", "editorial-alias", ""),
        ]

        self.assertEqual(
            proof.build_corpus(entries, set())["entries"],
            [
                {
                    "class": "library-attributed",
                    "name": "Synthetic_Library_000000AB",
                    "nid": "0x000000ab",
                    "library": "Synthetic_Library",
                },
                {
                    "class": "editorial-alias",
                    "name": "SyntheticExport350_660",
                    "nid": "0x000000cd",
                    "alias_of": "SyntheticExport",
                },
            ],
        )

    def test_corpus_omits_attribution_it_cannot_recover(self) -> None:
        """Generator input must not offer null metadata as a library name or alias target."""
        entries = [
            proof.Entry(0xAB, "SyntheticUnknown", "library-attributed-unknown-name", ""),
            proof.Entry(0xCD, "SyntheticAlias", "editorial-alias", ""),
        ]

        library, alias = proof.build_corpus(entries, set())["entries"]

        self.assertNotIn("library", library)
        self.assertNotIn("alias_of", alias)


class CommandLineTest(unittest.TestCase):
    def test_empty_header_fails_with_a_diagnostic_and_no_corpus(self) -> None:
        """An unusable header must fail visibly without creating generator input."""
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            header = Path(td) / "empty.h"
            corpus = Path(td) / "corpus.json"
            header.write_text(make_header([]), encoding="utf-8")
            stderr = io.StringIO()

            with contextlib.redirect_stderr(stderr):
                status = proof.main(["--header", str(header), "--emit-corpus", str(corpus)])

            self.assertEqual(status, 2)
            self.assertIn(f"no entries parsed from {header}", stderr.getvalue())
            self.assertFalse(corpus.exists())

    def test_emit_corpus_confirms_only_verified_names_from_sdk_list(self) -> None:
        """A supplied name list can confirm a derivation without proving or adding other rows."""
        import contextlib
        import io
        import json
        import tempfile

        verified, unknown = "SyntheticExport", "SyntheticUnknown"
        with tempfile.TemporaryDirectory() as td:
            header = Path(td) / "synthetic.h"
            output = Path(td) / "corpus.json"
            names = Path(td) / "sdk-names.txt"
            header.write_text(
                make_header([(proof.nid_of(verified), verified), (0xAB, unknown)]),
                encoding="utf-8",
            )
            names.write_text(f"  {verified}\t\n{unknown}\nSyntheticAbsent\n", encoding="utf-8")

            with contextlib.redirect_stdout(io.StringIO()):
                status = proof.main([
                    "--header", str(header), "--emit-corpus", str(output), "--pspsdk-names", str(names),
                ])

            self.assertEqual(status, 0)
            self.assertEqual(
                json.loads(output.read_text(encoding="utf-8"))["entries"],
                [
                    {"class": "pspsdk-sourced", "name": verified},
                    {"class": "unresolved", "name": unknown, "nid": "0x000000ab"},
                ],
            )

    def test_emit_corpus_creates_missing_parent_directories(self) -> None:
        """Callers can write generator input under a new output directory."""
        import contextlib
        import io
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            header = Path(td) / "synthetic.h"
            output = Path(td) / "new" / "subdir" / "corpus.json"
            header.write_text(make_header([(0xAB, "SyntheticUnknown")]), encoding="utf-8")

            with contextlib.redirect_stdout(io.StringIO()):
                status = proof.main(["--header", str(header), "--emit-corpus", str(output)])

            self.assertEqual(status, 0)
            self.assertTrue(output.is_file())

    def test_json_flag_prints_machine_readable_report(self) -> None:
        """Automation can parse stdout as a single JSON report."""
        import contextlib
        import io
        import json
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            header = Path(td) / "synthetic.h"
            header.write_text(make_header([(0xAB, "SyntheticUnknown")]), encoding="utf-8")
            stdout = io.StringIO()

            with contextlib.redirect_stdout(stdout):
                status = proof.main(["--header", str(header), "--json"])

        self.assertEqual(status, 0)
        report = json.loads(stdout.getvalue())
        self.assertEqual(report["total"], 1)
        self.assertEqual(report["entries"][0]["name"], "SyntheticUnknown")

    def test_human_summary_shows_verification_percentage(self) -> None:
        """A reader gets the verified fraction as a percentage as well as a count."""
        import contextlib
        import io
        import tempfile

        name = "SyntheticExport"
        with tempfile.TemporaryDirectory() as td:
            header = Path(td) / "synthetic.h"
            header.write_text(
                make_header([(proof.nid_of(name), name), (0xAB, "SyntheticUnknown")]),
                encoding="utf-8",
            )
            stdout = io.StringIO()

            with contextlib.redirect_stdout(stdout):
                status = proof.main(["--header", str(header)])

        self.assertEqual(status, 0)
        self.assertIn("independently reproducible: 1/2 (50.0%)", stdout.getvalue())


if __name__ == "__main__":
    unittest.main()
