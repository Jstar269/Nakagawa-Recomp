# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Tests for tools/waits_census.py (issue #339 acceptance)."""

from __future__ import annotations

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from typing import Any
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import waits_census


SAMPLE_MATRIX = """
# Sample

Exact names: `sceKernelCreateMbx` and `sceKernelDelayThread`.

Globs and calls are skipped: `sceIoWaitAsync*`, `sceKernelWaitSema(sema, 9, NULL)`,
`sce*`, `sceDisplayWaitVblankStartMulti(0)`.
"""


class ExtractApisTests(unittest.TestCase):
    def test_exact_names_only(self) -> None:
        apis = waits_census.extract_apis(SAMPLE_MATRIX)
        self.assertEqual(apis, ["sceKernelCreateMbx", "sceKernelDelayThread"])

    def test_globs_and_call_forms_excluded(self) -> None:
        apis = waits_census.extract_apis(SAMPLE_MATRIX)
        self.assertNotIn("sceIoWaitAsync", apis)
        self.assertNotIn("sceKernelWaitSema", apis)

    def test_family_shorthand_glob_ignored(self) -> None:
        text = "the `sceDisplayWaitVblank*` CB/Multi variants."
        self.assertEqual(waits_census.extract_apis(text), [])

    def test_underscore_and_digit_names(self) -> None:
        text = "use `__sceSasSetADSR` and `sceKernelWaitEventFlagCB`."
        self.assertEqual(
            waits_census.extract_apis(text),
            ["__sceSasSetADSR", "sceKernelWaitEventFlagCB"],
        )


class DispositionTests(unittest.TestCase):
    def test_missing_row_owner_is_339(self) -> None:
        census = waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": []})
        by_api = {r["api"]: r for r in census["rows"]}
        for api in ("sceKernelCreateMbx", "sceKernelDelayThread"):
            self.assertEqual(by_api[api]["disposition"], "missing")
            self.assertEqual(by_api[api]["owner"], "#339")

    def test_base_name_stays_missing_when_only_the_cb_variant_is_registered(self) -> None:
        """A base/`CB` pair is two real exports; a prefix is not a family.

        `sceKernelDelaySysClockThread` is a strict prefix of
        `sceKernelDelaySysClockThreadCB`, yet both are exact exports. Once the
        CB form is registered the base form must still read as a legitimate
        `missing` row under #339, not as prose shorthand for the other.
        """
        matrix = (
            "Exact names: `sceKernelDelaySysClockThread` and "
            "`sceKernelDelaySysClockThreadCB`."
        )
        manifest = {
            "registrations": [
                {
                    "nid": "0x00000010",
                    "name": "sceKernelDelaySysClockThreadCB",
                    "handler": "h_DelaySysClockThread",
                    "classification": "dedicated",
                    "status": "unreviewed",
                }
            ]
        }
        census = waits_census.build_census(matrix, manifest=manifest)
        by_api = {r["api"]: r for r in census["rows"]}
        base = by_api["sceKernelDelaySysClockThread"]
        self.assertEqual(base["disposition"], "missing")
        self.assertEqual(base["owner"], "#339")
        self.assertEqual(
            by_api["sceKernelDelaySysClockThreadCB"]["disposition"], "implemented"
        )

    def test_fake_success_maps_to_registered_and_363(self) -> None:
        manifest = {
            "registrations": [
                {
                    "nid": "0x00000010",
                    "name": "sceKernelCreateMbx",
                    "handler": "h_ok",
                    "classification": "fake_success",
                    "status": "stub",
                }
            ]
        }
        census = waits_census.build_census(SAMPLE_MATRIX, manifest=manifest)
        row = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
        self.assertEqual(row["disposition"], "registered")
        self.assertEqual(row["owner"], "#363")

    def test_controlled_unsupported_has_no_owner(self) -> None:
        manifest = {
            "registrations": [
                {
                    "nid": "0x00000010",
                    "name": "sceKernelCreateMbx",
                    "handler": "h_ControlledUnsupported",
                    "classification": "controlled_unsupported",
                    "status": "controlled_unsupported",
                }
            ]
        }
        census = waits_census.build_census(SAMPLE_MATRIX, manifest=manifest)
        row = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
        self.assertEqual(row["disposition"], "controlled-unsupported")
        self.assertEqual(row["owner"], "-")

    def test_unreviewed_dedicated_owner_is_341(self) -> None:
        manifest = {
            "registrations": [
                {
                    "nid": "0x00000010",
                    "name": "sceKernelCreateMbx",
                    "handler": "h_CreateMbx",
                    "classification": "dedicated",
                    "status": "unreviewed",
                }
            ]
        }
        census = waits_census.build_census(SAMPLE_MATRIX, manifest=manifest)
        row = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
        self.assertEqual(row["disposition"], "implemented")
        self.assertEqual(row["owner"], "#341")

    def test_partial_dedicated_has_no_default_owner(self) -> None:
        manifest = {
            "registrations": [
                {
                    "nid": "0x00000010",
                    "name": "sceKernelCreateMbx",
                    "handler": "h_CreateMbx",
                    "classification": "dedicated",
                    "status": "partial",
                }
            ]
        }
        census = waits_census.build_census(SAMPLE_MATRIX, manifest=manifest)
        row = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
        self.assertEqual(row["disposition"], "implemented")
        self.assertEqual(row["owner"], "-")

    def test_name_with_several_nids_reports_its_fake_success_registration(self) -> None:
        # The dedicated registration has the lower NID; the fake-success one must still
        # decide the row, or the #363 owner count misses it.
        manifest = {
            "registrations": [
                {
                    "nid": "0x00000010",
                    "name": "sceKernelCreateMbx",
                    "handler": "h_CreateMbx",
                    "classification": "dedicated",
                    "status": "partial",
                },
                {
                    "nid": "0x00000020",
                    "name": "sceKernelCreateMbx",
                    "handler": "h_ok",
                    "classification": "fake_success",
                    "status": "stub",
                },
            ]
        }
        census = waits_census.build_census(SAMPLE_MATRIX, manifest=manifest)
        row = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
        self.assertEqual(row["disposition"], "registered")
        self.assertEqual(row["owner"], "#363")
        self.assertEqual(row["nid"], "0x00000020")
        self.assertEqual(census["summary"]["by_owner"].get("#363"), 1)

    def test_name_with_several_equal_nids_keeps_the_lowest_nid(self) -> None:
        regs = [
            {"nid": f"0x0000003{i}", "name": "sceKernelCreateMbx", "handler": f"h_{i}",
             "classification": "dedicated", "status": "partial"}
            for i in (2, 1)
        ]
        census = waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": regs})
        row = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
        self.assertEqual(row["nid"], "0x00000031")

    def test_summary_counts_match_rows(self) -> None:
        census = waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": []})
        s = census["summary"]
        self.assertEqual(s["total_apis"], 2)
        self.assertEqual(s["by_disposition"]["missing"], 2)
        self.assertEqual(s["by_owner"]["#339"], 2)


class LiveManifestTests(unittest.TestCase):
    """Join against the real hle.c registrations (not a synthetic manifest)."""
    census: dict[str, Any]

    @classmethod
    def setUpClass(cls) -> None:
        cls.census = waits_census.build_census()

    def test_matrix_is_non_empty(self) -> None:
        self.assertGreaterEqual(self.census["summary"]["total_apis"], 50)

    def test_mailbox_apis_in_the_matrix_are_no_longer_missing(self) -> None:
        by_api = {r["api"]: r for r in self.census["rows"]}
        # Only the mailbox names the matrix itself names appear in the census;
        # Send/Poll/Cancel/Refer are registered in hle.c but are not matrix cells.
        for api in (
            "sceKernelCreateMbx",
            "sceKernelDeleteMbx",
            "sceKernelReceiveMbx",
            "sceKernelReceiveMbxCB",
        ):
            self.assertIn(api, by_api, f"{api} must appear in the matrix census")
            self.assertNotEqual(
                by_api[api]["disposition"],
                "missing",
                f"{api} is registered in hle.c but census reports missing",
            )
            self.assertEqual(by_api[api]["disposition"], "implemented")
            self.assertEqual(by_api[api]["status"], "partial")

    def test_all_eight_mailbox_nids_are_registered(self) -> None:
        from hle_manifest import build_manifest

        names = {r["name"] for r in build_manifest()["registrations"]}
        for api in (
            "sceKernelCreateMbx",
            "sceKernelDeleteMbx",
            "sceKernelSendMbx",
            "sceKernelReceiveMbx",
            "sceKernelReceiveMbxCB",
            "sceKernelPollMbx",
            "sceKernelCancelReceiveMbx",
            "sceKernelReferMbxStatus",
        ):
            self.assertIn(api, names, f"{api} must be registered in hle.c")

    def test_display_family_prose_is_not_a_census_name(self) -> None:
        """The matrix's `sceDisplay` prose named a family, not an export.

        Spelled as a bare exact backtick token it joined the census as a
        `missing` row that no NID can ever satisfy, inflating the #339 count.
        The prose now spells the family as the glob `sceDisplayWaitVblank*`,
        which `extract_apis` ignores, so the bare family token must not
        reappear while each concrete VBLANK variant keeps its own row.
        """
        rows = {r["api"]: r for r in self.census["rows"]}
        self.assertNotIn(
            "sceDisplay",
            rows,
            "bare family shorthand must not join the exact census",
        )
        for api in (
            "sceDisplayWaitVblank",
            "sceDisplayWaitVblankCB",
            "sceDisplayWaitVblankStart",
            "sceDisplayWaitVblankStartCB",
            "sceDisplayWaitVblankStartMulti",
            "sceDisplayWaitVblankStartMultiCB",
        ):
            self.assertIn(api, rows, f"{api} must remain its own census row")

    def test_every_row_has_an_allowed_disposition(self) -> None:
        for r in self.census["rows"]:
            self.assertIn(r["disposition"], waits_census.DISPOSITIONS, r["api"])

    def test_every_open_disposition_has_an_owner(self) -> None:
        for r in self.census["rows"]:
            if r["disposition"] in ("missing", "registered"):
                self.assertNotEqual(r["owner"], "-", r["api"])
            elif r["disposition"] == "implemented" and r["status"] == "unreviewed":
                self.assertEqual(r["owner"], "#341", r["api"])
            else:
                self.assertEqual(r["owner"], "-", r["api"])

    def test_rows_are_sorted_by_api(self) -> None:
        apis = [r["api"] for r in self.census["rows"]]
        self.assertEqual(apis, sorted(apis))

    def test_render_is_deterministic(self) -> None:
        a = waits_census.render_markdown(self.census)
        b = waits_census.render_markdown(waits_census.build_census())
        self.assertEqual(a, b)


def _reg(nid: str, classification: str, status: str, name: str = "sceKernelCreateMbx") -> dict:
    return {
        "nid": nid,
        "name": name,
        "handler": f"h_{nid}",
        "classification": classification,
        "status": status,
    }


def _owner_row(registrations: list[dict]) -> dict:
    census = waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": registrations})
    row: dict = next(r for r in census["rows"] if r["api"] == "sceKernelCreateMbx")
    return row


class ExtractApisEdgeTests(unittest.TestCase):
    def test_bare_prefix_and_newline_bodies_are_not_names(self) -> None:
        """A bare `sce` or a body spanning a line break is prose, not an export.

        A bare prefix would join the census as a `missing` row no NID can satisfy,
        and a trailing newline would put a name with a newline in it into the
        generated table.
        """
        text = "`sce` and `__sce` and `sceFoo\n` and `sceBar\nbaz`."
        self.assertEqual(waits_census.extract_apis(text), [])

    def test_inner_underscore_and_digit_names_are_exact_names(self) -> None:
        """Real exports carry digits and inner underscores; dropping them hides rows."""
        text = "`sceFoo_Bar` and `sceUtility2Dialog` and `sceX9`."
        self.assertEqual(
            waits_census.extract_apis(text),
            ["sceFoo_Bar", "sceUtility2Dialog", "sceX9"],
        )

    def test_duplicates_collapse_to_one_name(self) -> None:
        text = "`sceKernelDelayThread` then `sceKernelDelayThread` again."
        self.assertEqual(waits_census.extract_apis(text), ["sceKernelDelayThread"])


class SeverityTests(unittest.TestCase):
    """One name with several NIDs reports the most severe registration."""

    def test_fake_success_beats_unreviewed_whatever_the_nid_order(self) -> None:
        row = _owner_row([_reg("0x00000010", "dedicated", "unreviewed"), _reg("0x00000020", "fake_success", "stub")])
        self.assertEqual((row["owner"], row["nid"]), ("#363", "0x00000020"))

    def test_unreviewed_beats_settled_whatever_the_nid_order(self) -> None:
        low_settled = _owner_row([_reg("0x00000010", "dedicated", "partial"), _reg("0x00000020", "dedicated", "unreviewed")])
        self.assertEqual((low_settled["owner"], low_settled["nid"]), ("#341", "0x00000020"))
        low_unreviewed = _owner_row([_reg("0x00000010", "dedicated", "unreviewed"), _reg("0x00000020", "dedicated", "partial")])
        self.assertEqual((low_unreviewed["owner"], low_unreviewed["nid"]), ("#341", "0x00000010"))

    def test_controlled_unsupported_ties_with_settled_by_lowest_nid(self) -> None:
        row = _owner_row([_reg("0x00000020", "dedicated", "partial"), _reg("0x00000010", "controlled_unsupported", "controlled_unsupported")])
        self.assertEqual((row["disposition"], row["nid"]), ("controlled-unsupported", "0x00000010"))


class CensusShapeTests(unittest.TestCase):
    def test_missing_row_is_fully_described(self) -> None:
        """Consumers read every field of a missing row; each must be present and empty."""
        census = waits_census.build_census("`sceKernelCreateMbx`", manifest={"registrations": []})
        self.assertEqual(
            census["rows"],
            [
                {
                    "api": "sceKernelCreateMbx",
                    "disposition": "missing",
                    "owner": "#339",
                    "classification": "missing",
                    "status": None,
                    "handler": None,
                    "nid": None,
                }
            ],
        )

    def test_header_fields_identify_schema_and_sources(self) -> None:
        census = waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": []})
        self.assertEqual(census["schema"], 1)
        self.assertEqual(census["source"], "docs/PSP_INTR_WAITS_MATRIX.md")
        self.assertEqual(census["manifest_source"], waits_census.MANIFEST_SOURCE)
        self.assertTrue(census["manifest_source"])

    def test_owner_counts_are_sorted_by_owner(self) -> None:
        """The rendered open-owner list must not depend on matrix row order."""
        matrix = "`sceAaa` `sceBbb` `sceCcc`"
        manifest = {
            "registrations": [
                _reg("0x00000001", "fake_success", "stub", "sceAaa"),
                _reg("0x00000002", "dedicated", "unreviewed", "sceBbb"),
            ]
        }
        census = waits_census.build_census(matrix, manifest=manifest)
        self.assertEqual(list(census["summary"]["by_owner"].items()), [("#339", 1), ("#341", 1), ("#363", 1)])

    def test_settled_rows_are_not_counted_as_open_owners(self) -> None:
        census = waits_census.build_census(
            SAMPLE_MATRIX, manifest={"registrations": [_reg("0x00000001", "dedicated", "partial")]}
        )
        self.assertEqual(census["summary"]["by_owner"], {"#339": 1})
        self.assertEqual(census["summary"]["by_disposition"]["implemented"], 1)


class RenderTests(unittest.TestCase):
    def test_empty_fields_render_as_dash_and_filled_fields_are_quoted(self) -> None:
        """The Markdown table has a fixed seven-column shape with `-` for empty cells."""
        census = waits_census.build_census("`sceKernelCreateMbx`", manifest={"registrations": []})
        census["rows"].append(
            {
                "api": "sceX",
                "disposition": "implemented",
                "owner": "-",
                "classification": None,
                "status": None,
                "handler": None,
                "nid": None,
            }
        )
        census["rows"].append(
            {
                "api": "sceY",
                "disposition": "implemented",
                "owner": "-",
                "classification": "dedicated",
                "status": "partial",
                "handler": "h_Y",
                "nid": "0x00000001",
            }
        )
        lines = waits_census.render_markdown(census).split("\n")
        self.assertIn("| `sceKernelCreateMbx` | missing | #339 | missing | - | - | - |", lines)
        self.assertIn("| `sceX` | implemented | - | - | - | - | - |", lines)
        self.assertIn("| `sceY` | implemented | - | dedicated | partial | `h_Y` | `0x00000001` |", lines)

    def test_open_owner_section_appears_only_with_open_owners(self) -> None:
        none_open = waits_census.build_census(
            SAMPLE_MATRIX, manifest={"registrations": [_reg("0x00000001", "dedicated", "partial")]}
        )
        none_open["summary"]["by_owner"] = {}
        self.assertNotIn("Open-owner counts:", waits_census.render_markdown(none_open))
        text = waits_census.render_markdown(
            waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": []})
        )
        self.assertIn("Open-owner counts:\n\n- #339: 2\n", text)
        self.assertTrue(text.endswith("|\n"))


class MainTests(unittest.TestCase):
    """The CLI contract: exit codes, messages, and what it does or does not write."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        self.census = waits_census.build_census(SAMPLE_MATRIX, manifest={"registrations": []})
        self.text = waits_census.render_markdown(self.census)
        patcher = mock.patch.object(waits_census, "build_census", lambda: self.census)
        patcher.start()
        self.addCleanup(patcher.stop)

    def _run(self, *argv: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = waits_census.main(list(argv))
        return rc, out.getvalue(), err.getvalue()

    def test_write_creates_parent_directories_and_lf_only_file(self) -> None:
        target = self.dir / "nested" / "deeper" / "census.md"
        rc, out, _ = self._run("--out", str(target))
        self.assertEqual(rc, 0)
        self.assertIn("wrote", out)
        self.assertEqual(target.read_bytes(), self.text.encode("utf-8"))
        self.assertNotIn(b"\r", target.read_bytes())

    def test_check_never_writes_a_missing_file(self) -> None:
        target = self.dir / "census.md"
        rc, out, err = self._run("--check", "--out", str(target))
        self.assertEqual(rc, 1)
        self.assertIn("missing", err)
        self.assertEqual(out, "")
        self.assertFalse(target.exists())

    def test_check_reports_a_stale_file_and_leaves_it_alone(self) -> None:
        target = self.dir / "census.md"
        target.write_text("old\n", encoding="utf-8")
        rc, out, err = self._run("--check", "--out", str(target))
        self.assertEqual(rc, 1)
        self.assertIn("stale", err)
        self.assertEqual(out, "")
        self.assertEqual(target.read_text(encoding="utf-8"), "old\n")

    def test_check_accepts_a_current_file(self) -> None:
        target = self.dir / "census.md"
        self.assertEqual(self._run("--out", str(target))[0], 0)
        rc, out, err = self._run("--check", "--out", str(target))
        self.assertEqual((rc, err), (0, ""))
        self.assertIn("is current", out)

    def test_any_generation_failure_is_exit_2_with_the_reason(self) -> None:
        """Fail closed on any error, not only a known type, and name the cause."""
        target = self.dir / "census.md"
        for exc in (RuntimeError("boom"), KeyError("k"), OSError("disk")):
            with self.subTest(exc=type(exc).__name__):
                with mock.patch.object(waits_census, "build_census", side_effect=exc):
                    rc, out, err = self._run("--out", str(target))
                self.assertEqual(rc, 2)
                self.assertEqual(out, "")
                self.assertTrue(err.startswith("waits_census: "), err)
                self.assertFalse(target.exists())

    def test_generation_failure_beats_check(self) -> None:
        with mock.patch.object(waits_census, "build_census", side_effect=RuntimeError("boom")):
            rc, _, err = self._run("--check", "--out", str(self.dir / "census.md"))
        self.assertEqual(rc, 2)
        self.assertIn("boom", err)


class CommittedDocTests(unittest.TestCase):
    def test_checked_in_census_is_current(self) -> None:
        self.assertEqual(
            waits_census.main(["--check"]),
            0,
            "docs/PSP_INTR_WAITS_CENSUS.md is stale; run python tools/regen_all.py",
        )


if __name__ == "__main__":
    unittest.main()
