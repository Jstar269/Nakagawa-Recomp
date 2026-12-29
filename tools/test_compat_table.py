# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""tools/compat_table.py: the tier rules, and that no identifier of a private disc leaves it."""

from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
from typing import Any, cast
import unittest
from unittest import mock

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import compat_table  # noqa: E402
from nk_core import disc_verify  # noqa: E402

ROOT = TOOLS.parent
COMMIT = "0123456789abcdef0123456789abcdef01234567"


def record(disc_id: str, title: str, outcome: str, *, frames: int = 0, failure: str | None = None,
           tier: str | None = None, sha1: str = "ab" * 20) -> dict:
    """One manifest record shaped as tools/library_build.py writes it, with identifying text."""
    source = f"{title} [fan patch]/{title} (Japan).iso"
    built = outcome == "BUILT"
    row = {
        "source_key": source.casefold(), "source": source, "size_bytes": 1, "mtime_ns": 1,
        "outcome": outcome, "disc_id": disc_id, "title": title, "disc_version": "1.00",
        "identify_error": None, "work_dir": f"G:\\Library\\work\\{disc_id}-0123456789",
        "failure_class": failure if not built else "NONE",
        "run_settings": {"title_timeout_seconds": 2400, "launch_timeout_seconds": 30,
                         "source_commit": COMMIT},
    }
    if built:
        row["launch"] = {"presentation": "FRAME_SUBMITTED" if frames else "NO_FRAME_SUBMISSIONS",
                         "frame_submissions": frames, "failure_class": failure}
    if tier is not None:
        row["verification"] = {"sha1": sha1, "crc32": "cafe0123", "size_bytes": 1, "tier": tier,
                               "redump_name": f"{title} (Japan)"}
    return row


def manifest(titles: list[dict]) -> dict:
    return {"format": "nakagawa-library-build", "schema_version": 1,
            "updated_at": "2026-10-31T00:00:00Z", "disc_root": "G:\\Private Games",
            "user_data_root": "G:\\Private Data",
            "datafile": {"name": "Sony - PlayStation Portable", "version": "2026-06-13",
                         "discs": 3500, "checked_at": "2026-10-31T00:00:00Z"},
            "titles": titles}


SAMPLE = manifest([
    record("TEST71001", "Silver Lantern", "BUILT", frames=12, failure="LAUNCH_TIMEOUT",
           tier=disc_verify.VERIFIED_RETAIL),
    record("TEST71001", "Silver Lantern", "BUILT", frames=0, failure="UNSUPPORTED_IMPORT",
           tier=disc_verify.MODIFIED, sha1="cd" * 20),
    record("TEST71002", "Quiet Harbor", "BUILD_FAILED", failure="COMPILE_FAILED",
           tier=disc_verify.UNKNOWN),
    record("TEST71003", "Lantern Road", "TIMED_OUT", failure="TITLE_TIME_BUDGET"),
    record("TEST71004", "Glass Orchard", "BUILT", frames=3, failure="A_PRIVATE_FREE_TEXT_CAUSE",
           tier=disc_verify.VERIFIED_RETAIL),
    record("TEST71005", "Copper Tide", "PENDING"),
    record("TEST71006", "Copper Tide Again", "DUPLICATE"),
    record("TEST71007", "Replaced Variant", "REPLACED"),
])


class TierRuleTests(unittest.TestCase):
    def test_each_outcome_lands_in_its_tier(self) -> None:
        self.assertEqual(compat_table.tier_of(record("A", "B", "BUILD_FAILED")),
                         compat_table.NOT_BUILT)
        self.assertEqual(compat_table.tier_of(record("A", "B", "TIMED_OUT")), compat_table.NOT_BUILT)
        self.assertEqual(compat_table.tier_of(record("A", "B", "NO_REPORT")), compat_table.NOT_BUILT)
        self.assertEqual(compat_table.tier_of(record("A", "B", "BUILT")), compat_table.NO_FRAME)
        self.assertEqual(compat_table.tier_of(record("A", "B", "BUILT", frames=1)),
                         compat_table.DRAWS_FRAMES)
        self.assertIsNone(compat_table.tier_of(record("A", "B", "PENDING")))
        self.assertIsNone(compat_table.tier_of(record("A", "B", "RUNNING")))
        self.assertIsNone(compat_table.tier_of(record("A", "B", "DUPLICATE")))
        self.assertIsNone(compat_table.tier_of(record("A", "B", "REPLACED")))

    def test_counts_by_tier_verification_and_cause(self) -> None:
        summary = compat_table.summarize(SAMPLE)
        self.assertEqual(summary["counted"], 5)
        tiers = summary["tiers"]
        self.assertEqual(tiers[compat_table.DRAWS_FRAMES][disc_verify.VERIFIED_RETAIL], 2)
        self.assertEqual(tiers[compat_table.NO_FRAME][disc_verify.MODIFIED], 1)
        self.assertEqual(tiers[compat_table.NOT_BUILT][disc_verify.UNKNOWN], 1)
        self.assertEqual(tiers[compat_table.NOT_BUILT][disc_verify.NOT_CHECKED], 1)
        self.assertEqual(summary["left_out"], {"not_built_yet": 2, "copies": 1})
        causes = {(row["tier"], row["cause"]): (row["discs"], row["issue"])
                  for row in summary["causes"]}
        self.assertEqual(causes[(compat_table.NOT_BUILT, "COMPILE_FAILED")], (1, None))
        self.assertEqual(causes[(compat_table.NO_FRAME, "UNSUPPORTED_IMPORT")], (1, 6266))
        # A cause outside the failure-code taxonomy is never printed by name.
        self.assertEqual(causes[(compat_table.DRAWS_FRAMES, compat_table.OTHER_CAUSE)], (1, None))
        self.assertEqual(summary["settings"], [{"title_timeout_seconds": 2400,
                                                "launch_timeout_seconds": 30,
                                                "source_commit": COMMIT[:12], "decrypt": None,
                                                "discs": 5}])

    def test_a_clean_end_after_frames_is_named_not_none(self) -> None:
        """#3382: a launch that drew frames and then ended cleanly names how, in plain words,
        where an older run printed 'none named'."""
        sample = manifest([
            record("TEST71021", "Paper Kite", "BUILT", frames=5, failure="GUEST_EXIT_REQUESTED"),
            record("TEST71022", "Paper Kite Two", "BUILT", frames=5, failure="GUEST_THREADS_ENDED"),
            record("TEST71023", "Paper Kite Three", "BUILT", frames=5,
                   failure="GUEST_THREADS_ASLEEP"),
        ])
        summary = compat_table.summarize(sample)
        causes = {row["cause"]: row["discs"] for row in summary["causes"]}
        self.assertEqual(causes, {"GUEST_EXIT_REQUESTED": 1, "GUEST_THREADS_ENDED": 1,
                                  "GUEST_THREADS_ASLEEP": 1})
        text = compat_table.render_markdown(summary, "2026-11-30")
        self.assertIn("`GUEST_EXIT_REQUESTED` (the game asked to exit after presenting frames) | 1 |",
                      text)
        self.assertIn("`GUEST_THREADS_ENDED` (every game thread ended after presenting frames) | 1 |",
                      text)
        self.assertIn("`GUEST_THREADS_ASLEEP` (every remaining game thread went to sleep with nothing "
                      "left to wake it) | 1 |", text)
        self.assertNotIn("none named", text)
        compat_table.check_public(text, sample)

    def test_a_time_limit_end_says_whether_the_game_was_still_presenting(self) -> None:
        """#3382: a game still presenting at the limit and one that stopped are separate rows,
        each in plain words, never one 'still running' bucket."""
        sample = manifest([
            record("TEST71011", "Amber Gate", "BUILT", frames=40,
                   failure="LAUNCH_TIMEOUT_PRESENTING"),
            record("TEST71012", "Amber Gate Two", "BUILT", frames=40,
                   failure="LAUNCH_TIMEOUT_PRESENTING"),
            record("TEST71013", "Still Pond", "BUILT", frames=2,
                   failure="LAUNCH_TIMEOUT_NO_NEW_FRAMES"),
            record("TEST71014", "Still Pond Two", "BUILT", frames=0,
                   failure="LAUNCH_TIMEOUT_NO_NEW_FRAMES"),
        ])
        summary = compat_table.summarize(sample)
        causes = {(row["tier"], row["cause"]): row["discs"] for row in summary["causes"]}
        self.assertEqual(causes, {
            (compat_table.DRAWS_FRAMES, "LAUNCH_TIMEOUT_PRESENTING"): 2,
            (compat_table.DRAWS_FRAMES, "LAUNCH_TIMEOUT_NO_NEW_FRAMES"): 1,
            (compat_table.NO_FRAME, "LAUNCH_TIMEOUT_NO_NEW_FRAMES"): 1,
        })
        text = compat_table.render_markdown(summary, "2026-11-30")
        self.assertIn("`LAUNCH_TIMEOUT_PRESENTING` (still presenting new frames when its first "
                      "launch's time limit ended it) | 2 |", text)
        self.assertIn("`LAUNCH_TIMEOUT_NO_NEW_FRAMES` (no new frame in the last 10 s of its first "
                      "launch; the report names what the game's threads were waiting on) | 1 |", text)
        compat_table.check_public(text, sample)

    def test_first_launch_description_requires_a_ready_package(self) -> None:
        block = compat_table.render_markdown(compat_table.summarize(SAMPLE), "2026-10-31")
        # The sample has two entries in Does not build; neither has a launch record.
        self.assertIn("| Does not build | 0 | 0 | 1 | 1 | 2 |", block)
        self.assertIn(
            "The library build only tries to start a game once its package is ready. "
            "The startup check runs without a game window, and nobody presses buttons. "
            "The runtime can still send the game an automatic START press.",
            block,
        )
        self.assertNotIn("gives each disc one hidden first launch", block)

    def test_higher_tiers_say_not_measured_and_settings_are_named(self) -> None:
        block = compat_table.render_markdown(compat_table.summarize(SAMPLE), "2026-10-31")
        self.assertIn("| Reaches menus | not measured |", block)
        self.assertIn("| Playable start to end | not measured |", block)
        self.assertIn("commit `0123456789ab`, with a 2400 s time budget per disc and a 30 s "
                      "first launch", block)
        # SAMPLE has 2 of its 5 discs in Does not build: the settings sentence counts the discs
        # run with those settings and never says that all 5 were built (#4090).
        self.assertIn("| Does not build | 0 | 0 | 1 | 1 | 2 |", block)
        self.assertIn("5 disc images counted. 5 discs run at commit `0123456789ab`", block)
        self.assertNotIn(" built from ", block)
        self.assertIn("3,500 discs, version 2026-06-13", block)
        self.assertIn(
            "2 without a current package in this run (not built yet or replaced by a later "
            "same-ID build), and 1 copy of a disc already counted.",
            block,
        )
        # A store copy lands in the unlisted column too, so its heading claims no change (#5549).
        self.assertIn("| Tier | Verified retail | Unlisted copy | Unknown | Not checked | All |", block)
        self.assertNotIn("**Modified**", block)
        # The list in SAMPLE records no serials, so the summary says Unknown is not Modified.
        self.assertIn("A lone fan translation counts as **Unknown**", block)
        with_serials = json.loads(json.dumps(SAMPLE))
        with_serials["datafile"]["serials"] = 12
        self.assertNotIn("lone fan translation",
                         compat_table.render_markdown(compat_table.summarize(with_serials),
                                                      "2026-10-31"))
        mixed = json.loads(json.dumps(SAMPLE))
        mixed["titles"][0]["run_settings"]["title_timeout_seconds"] = 5400
        self.assertIn("not all run with the same settings",
                      compat_table.render_markdown(compat_table.summarize(mixed), "2026-10-31"))
        # Decrypting or not is a setting of its own: the runs are not compared as one.
        decrypting = json.loads(json.dumps(SAMPLE))
        for index, title in enumerate(decrypting["titles"]):
            if isinstance(title.get("run_settings"), dict):
                title["run_settings"]["decrypt"] = index == 0
        block = compat_table.render_markdown(compat_table.summarize(decrypting), "2026-10-31")
        self.assertIn("decrypting each disc's program", block)
        self.assertIn("without decrypting", block)
        self.assertIn("not all run with the same settings", block)


class PrivacyTests(unittest.TestCase):
    def test_no_identifier_of_the_input_reaches_the_summary(self) -> None:
        block = compat_table.render_markdown(compat_table.summarize(SAMPLE), "2026-10-31")
        payload = json.dumps(compat_table.summarize(SAMPLE))
        compat_table.check_public(block, SAMPLE)
        compat_table.check_public(payload, SAMPLE)
        for text in (block, payload):
            for row in SAMPLE["titles"]:
                for value in (row["disc_id"], row["title"], row["source"], row["work_dir"]):
                    self.assertNotIn(value.casefold(), text.casefold())
                verification = row.get("verification") or {}
                for value in (verification.get("sha1"), verification.get("redump_name")):
                    if value:
                        self.assertNotIn(value.casefold(), text.casefold())
            self.assertNotIn("A_PRIVATE_FREE_TEXT_CAUSE", text)
            self.assertIsNone(re.search(r"[A-Z]{4}-?[0-9]{5}", text))
            self.assertNotIn("Private", text)

    def test_the_guard_refuses_a_summary_that_names_a_disc(self) -> None:
        block = compat_table.render_markdown(compat_table.summarize(SAMPLE), "2026-10-31")
        for leak in ("Quiet Harbor", "quiet harbor", "TEST71001", "TEST-71001", "ab" * 20,
                     "G:\\Private Games", "Lantern Road (Japan)"):
            with self.subTest(leak=leak), self.assertRaises(compat_table.PrivacyError):
                compat_table.check_public(block + f"\n{leak}\n", SAMPLE)
        # Folders named only with the summary's own words don't stop it.
        plain = manifest([record("TEST71008", "Quiet Field", "BUILT", frames=1)])
        plain["titles"][0]["source"] = "Library/Modified/Redump/Quiet Field (Japan).iso"
        compat_table.check_public(
            compat_table.render_markdown(compat_table.summarize(plain), "2026-10-31"), plain)
        # Free text in the datafile's version field is never published.
        noted = json.loads(json.dumps(SAMPLE))
        noted["datafile"]["version"] = "my private note"
        self.assertIsNone(compat_table.summarize(noted)["datafile"]["version"])
        self.assertNotIn("private note", compat_table.render_markdown(
            compat_table.summarize(noted), "2026-10-31"))
        # Settings of another shape count as unrecorded, never as text or a crash.
        odd = json.loads(json.dumps(SAMPLE))
        odd["titles"][0]["run_settings"] = {"title_timeout_seconds": "2400 private",
                                            "launch_timeout_seconds": [30],
                                            "source_commit": "x"}
        rows = compat_table.summarize(odd)["settings"]
        self.assertIn({"title_timeout_seconds": None, "launch_timeout_seconds": None,
                       "source_commit": None, "decrypt": None, "discs": 1}, rows)
        self.assertIn("or 1 other disc, the Nakagawa version, the time limit and the launch time weren't recorded",
                      compat_table.render_markdown(compat_table.summarize(odd), "2026-10-31"))
        # A disc named like part of a cause name is not a leak by itself.
        named_exit = manifest([record("TEST71007", "EXIT", "BUILT", failure="EXITED_ZERO_BEFORE_HLE")])
        compat_table.check_public(
            compat_table.render_markdown(compat_table.summarize(named_exit), "2026-10-31"),
            named_exit)

    def test_cli_writes_the_document_block_and_json(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / "library-build.json"
            source.write_text(json.dumps(SAMPLE), encoding="utf-8")
            doc = root / "COMPATIBILITY.md"
            doc.write_text(f"# Compatibility\n\nBefore.\n\n{compat_table.DOC_BEGIN}\nold\n"
                           f"{compat_table.DOC_END}\n\nAfter.\n", encoding="utf-8")
            self.assertEqual(compat_table.main([str(source), "--write-doc", str(doc),
                                                "--json", str(root / "summary.json")]), 0)
            text = doc.read_text(encoding="utf-8")
            self.assertTrue(text.startswith("# Compatibility\n\nBefore.\n\n"))
            self.assertTrue(text.endswith(f"{compat_table.DOC_END}\n\nAfter.\n"))
            self.assertNotIn("\nold\n", text)
            self.assertIn("Whole library, 2026-10-31: 5 disc images counted.", text)
            self.assertEqual(json.loads((root / "summary.json").read_text(encoding="utf-8"))
                             ["counted"], 5)

    def test_the_cli_never_writes_over_its_manifest_or_one_output_twice(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source = root / "library-build.json"
            source.write_text(json.dumps(SAMPLE), encoding="utf-8")
            before = source.read_bytes()
            for extra in (["--json", str(source)],
                          ["--output", str(root / "same.md"), "--json", str(root / "same.md")]):
                with self.subTest(extra=extra):
                    with contextlib.redirect_stderr(io.StringIO()):
                        with self.assertRaises(SystemExit):
                            compat_table.main([str(source), *extra])
                    self.assertEqual(source.read_bytes(), before)
                    self.assertFalse((root / "same.md").exists())
            # A hard link to the manifest is the manifest.
            linked = root / "linked.json"
            try:
                os.link(source, linked)
            except OSError:
                self.skipTest("this filesystem makes no hard links")
            with contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    compat_table.main([str(source), "--json", str(linked)])
            self.assertEqual(source.read_bytes(), before)

    def test_the_compatibility_page_has_one_generated_block(self) -> None:
        text = (ROOT / "docs" / "COMPATIBILITY.md").read_text(encoding="utf-8")
        self.assertEqual(text.count(compat_table.DOC_BEGIN), 1)
        self.assertEqual(text.count(compat_table.DOC_END), 1)
        start = text.index(compat_table.DOC_BEGIN)
        block = text[start:text.index(compat_table.DOC_END) + len(compat_table.DOC_END)]
        for shape in compat_table._IDENTIFIER_SHAPES:
            self.assertIsNone(shape.search(block))


class ReleaseValidationTests(unittest.TestCase):
    def setUp(self) -> None:
        tree = tempfile.TemporaryDirectory()
        self.addCleanup(tree.cleanup)
        root = Path(tree.name)
        self.source = root / "library-build.json"
        self.plan_path = root / "release-plan.json"
        self.doc = root / "COMPATIBILITY.md"
        self.output = root / "summary.json"
        self.settings = {
            "source_commit": COMMIT, "title_timeout_seconds": 2400,
            "launch_timeout_seconds": 30, "decrypt": False,
        }
        self.data = manifest([
            record("TEST72001", "Release Fixture One", "BUILT", frames=2,
                   tier=disc_verify.VERIFIED_RETAIL),
            record("TEST72002", "Release Fixture Two", "BUILD_FAILED", failure="COMPILE_FAILED",
                   tier=disc_verify.UNKNOWN, sha1="ef" * 20),
        ])
        self.data["settings"] = dict(self.settings, jobs=1, priority="normal")
        for row in self.data["titles"]:
            row["run_settings"] = dict(self.settings)
        self.plan_sources: list[dict[str, str | int]] = [
            {"source": row["source"], "size_bytes": row["size_bytes"],
             "sha1": row["verification"]["sha1"]}
            for row in self.data["titles"]
        ]
        self.plan = {
            "format": "nakagawa-compat-release-plan", "schema_version": 1,
            "settings": dict(self.settings),
            "sources": self.plan_sources,
        }
        self.doc.write_text(f"Before\n{compat_table.DOC_BEGIN}\nold\n"
                            f"{compat_table.DOC_END}\nAfter\n", encoding="utf-8")
        self.output.write_bytes(b"old summary\n")

    def run_export(self, *, release: bool = True) -> int:
        self.source.write_text(json.dumps(self.data), encoding="utf-8")
        self.plan_path.write_text(json.dumps(self.plan), encoding="utf-8")
        args = [str(self.source), "--write-doc", str(self.doc), "--json", str(self.output)]
        if release:
            args.extend(("--release-plan", str(self.plan_path)))
        return cast(int, compat_table.main(args))

    def assert_refuses(self, reason: str) -> None:
        before = (self.doc.read_bytes(), self.output.read_bytes())
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as error:
            self.run_export()
        self.assertEqual(error.exception.code, 2)
        self.assertIn(reason, stderr.getvalue())
        self.assertNotIn("Release Fixture", stderr.getvalue())
        self.assertEqual((self.doc.read_bytes(), self.output.read_bytes()), before)

    def test_matching_candidate_publishes_aggregate_without_corpus_fields(self) -> None:
        self.assertEqual(self.run_export(), 0)
        summary = json.loads(self.output.read_text(encoding="utf-8"))
        self.assertEqual(summary["counted"], 2)
        self.assertEqual(summary["settings"], [dict(self.settings, source_commit=COMMIT[:12], discs=2)])
        for path in (self.output, self.doc):
            for secret in ("TEST72001", "Release Fixture One", "ab" * 20):
                self.assertNotIn(secret, path.read_text(encoding="utf-8"))

    def test_stale_top_level_source_is_refused(self) -> None:
        self.data["settings"]["source_commit"] = "a" * 40
        self.assert_refuses("release manifest settings differ from the plan")

    def test_stale_or_missing_attempt_settings_are_refused(self) -> None:
        for changed in (dict(self.settings, source_commit="a" * 40),
                        dict(self.settings, launch_timeout_seconds=31),
                        dict(self.settings, decrypt=True), None):
            with self.subTest(changed=changed):
                self.data["titles"][1]["run_settings"] = changed
                self.assert_refuses("release row settings differ from the plan")

    def test_missing_substituted_or_repeated_source_is_refused(self) -> None:
        rows = self.data["titles"]
        replacement = dict(rows[1], source="Synthetic replacement.iso")
        for changed in ([rows[0]], [rows[0], replacement], [rows[0], rows[0]]):
            with self.subTest(changed=changed):
                self.data["titles"] = changed
                self.assert_refuses("release corpus membership differs from the plan")

    def test_same_source_with_different_identity_is_refused(self) -> None:
        row = self.data["titles"][1]
        row["verification"]["sha1"] = "ba" * 20
        self.assert_refuses("release corpus identity differs from the plan")
        row["verification"]["sha1"] = self.plan_sources[1]["sha1"]
        row["verification"]["size_bytes"] = row["size_bytes"] + 1
        self.assert_refuses("release corpus identity is unverified")

    def test_unattempted_source_is_refused(self) -> None:
        self.data["titles"][1]["outcome"] = "PENDING"
        self.assert_refuses("release corpus has unfinished or unknown outcomes")

    def test_copy_of_replaced_package_counts_as_a_copy(self) -> None:
        previous, current = self.data["titles"]
        previous.update(outcome="REPLACED", replaced_by=current["source"])
        current.update(outcome="BUILT", disc_id=previous["disc_id"])
        copy = dict(previous, source="Synthetic identical copy.iso", outcome="DUPLICATE",
                    duplicate_of=previous["source"])
        copy.pop("run_settings")
        self.data["titles"].append(copy)
        self.plan_sources.append(dict(self.plan_sources[0], source=copy["source"]))
        self.assertEqual(self.run_export(), 0)
        summary = json.loads(self.output.read_text(encoding="utf-8"))
        self.assertEqual(summary["counted"], 1)
        self.assertEqual(summary["left_out"], {"not_built_yet": 1, "copies": 1})

        copy["duplicate_of"] = current["source"]
        self.assert_refuses("release corpus copy does not match its counted source")
        copy["duplicate_of"] = previous["source"]
        current.update(outcome="REPLACED", replaced_by=previous["source"])
        self.assert_refuses("release corpus replacement references form a cycle")

    def test_private_release_plan_cannot_be_an_output(self) -> None:
        self.plan_path.write_text(json.dumps(self.plan), encoding="utf-8")
        before = self.plan_path.read_bytes()
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
            compat_table.main([str(self.source), "--release-plan", str(self.plan_path),
                               "--json", str(self.plan_path)])
        self.assertEqual(error.exception.code, 2)
        self.assertEqual(self.plan_path.read_bytes(), before)
        self.assertFalse(self.source.exists())

    def test_public_document_requires_release_plan_and_block_replacement(self) -> None:
        root = self.doc.parent
        destination = root / "docs" / "COMPATIBILITY.md"
        destination.parent.mkdir()
        self.doc = destination
        before = f"Before\n{compat_table.DOC_BEGIN}\nold\n{compat_table.DOC_END}\n".encode()
        destination.write_bytes(before)
        with mock.patch.object(compat_table, "ROOT", root):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as error:
                self.run_export(release=False)
            self.assertEqual(error.exception.code, 2)
            self.assertIn("the repository compatibility table requires --release-plan",
                          stderr.getvalue())
            self.assertEqual(destination.read_bytes(), before)
            self.assertEqual(self.output.read_bytes(), b"old summary\n")

            for flag in ("--output", "--json"):
                with self.subTest(flag=flag):
                    stderr = io.StringIO()
                    with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as error:
                        compat_table.main([str(self.source), "--release-plan", str(self.plan_path),
                                           flag, str(destination)])
                    self.assertEqual(error.exception.code, 2)
                    self.assertIn("use --write-doc for the repository compatibility table",
                                  stderr.getvalue())
                    self.assertEqual(destination.read_bytes(), before)

            self.data["titles"][0]["run_settings"]["source_commit"] = "a" * 40
            self.assert_refuses("release row settings differ from the plan")
            self.data["titles"][0]["run_settings"] = dict(self.settings)
            self.assertEqual(self.run_export(), 0)
            self.assertNotEqual(destination.read_bytes(), before)
            self.assertEqual(json.loads(self.output.read_text(encoding="utf-8"))["counted"], 2)

    def test_hardlink_to_public_document_requires_release_plan(self) -> None:
        root = self.doc.parent
        destination = root / "docs" / "COMPATIBILITY.md"
        destination.parent.mkdir()
        self.doc.replace(destination)
        try:
            os.link(destination, self.doc)
        except OSError:
            self.skipTest("this filesystem makes no hard links")
        before = destination.read_bytes()
        with mock.patch.object(compat_table, "ROOT", root):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as error:
                self.run_export(release=False)
            self.assertEqual(error.exception.code, 2)
            self.assertIn("the repository compatibility table requires --release-plan",
                          stderr.getvalue())
            self.assertEqual(destination.read_bytes(), before)
            self.assertEqual(self.output.read_bytes(), b"old summary\n")

    def test_diagnostic_export_can_read_historical_rows(self) -> None:
        self.data["titles"][1].pop("run_settings")
        self.data.pop("settings")
        self.assertEqual(self.run_export(release=False), 0)
        summary = json.loads(self.output.read_text(encoding="utf-8"))
        self.assertEqual(summary["counted"], 2)
        self.assertTrue(any(row["source_commit"] is None for row in summary["settings"]))

    def corpus_with_replacement(self) -> tuple[dict, dict]:
        previous, current = self.data["titles"]
        previous.update(outcome="REPLACED", replaced_by=current["source"])
        current.update(outcome="BUILT", disc_id=previous["disc_id"])
        return previous, current

    def test_a_plan_of_another_format_or_version_is_refused(self) -> None:
        """A plan that is not this format, or whose version only equals 1 (True) or is another
        value, must not authorise a publication."""
        good = dict(self.plan)
        for changed in ({"format": "other"}, {"schema_version": True}, {"schema_version": 2},
                        {"schema_version": "1"}, {"schema_version": None}):
            with self.subTest(changed=changed):
                self.plan = dict(good, **changed)
                self.assert_refuses("release plan is not a supported compatibility release plan")

    def test_a_manifest_of_another_format_or_version_is_refused(self) -> None:
        """The same rule for the candidate's manifest: a boolean or another version is no match."""
        for changed in ({"format": "other"}, {"schema_version": True}, {"schema_version": 2},
                        {"schema_version": None}):
            with self.subTest(changed=changed):
                good = dict(self.data)
                self.data.update(changed)
                self.assert_refuses("release input is not a supported library-build manifest")
                self.data = good

    def test_a_plan_missing_any_setting_is_refused(self) -> None:
        """Every one of the four settings must be recorded in the plan, decrypt included, or two
        sweeps could not be told apart."""
        for key in self.settings:
            with self.subTest(missing=key):
                self.plan["settings"] = {k: v for k, v in self.settings.items() if k != key}
                self.assert_refuses("release plan settings are incomplete or invalid")
        self.plan["settings"] = dict(self.settings, title_timeout_seconds=0)
        self.assert_refuses("release plan settings are incomplete or invalid")

    def test_a_plan_with_a_bad_corpus_is_refused(self) -> None:
        """The plan must name a nonempty corpus of distinct sources, each with a whole-image size
        and a lowercase SHA-1, so the export compares against something real."""
        good = [dict(entry) for entry in self.plan_sources]
        invalid = "release plan has an invalid or repeated corpus entry"
        cases = [
            ("release plan must name its expected corpus", []),
            ("release plan has an invalid corpus entry", [good[0], "not an entry"]),
            (invalid, [dict(good[0], source=""), good[1]]),
            (invalid, [*good, dict(good[0])]),
            (invalid, [dict(good[0], size_bytes=-1), good[1]]),
            (invalid, [dict(good[0], size_bytes=True), good[1]]),
            (invalid, [dict(good[0], size_bytes="1"), good[1]]),
            (invalid, [dict(good[0], sha1=str(good[0]["sha1"]).upper()), good[1]]),
            (invalid, [dict(good[0], sha1=str(good[0]["sha1"]) + "0"), good[1]]),
            (invalid, [dict(good[0], sha1=None), good[1]]),
        ]
        for reason, sources in cases:
            with self.subTest(reason=reason, sources=sources):
                self.plan["sources"] = sources
                self.assert_refuses(reason)

    def test_a_row_listed_twice_is_refused_even_when_the_corpus_is_complete(self) -> None:
        """A repeated row must not be quietly collapsed into one when every planned source is
        still present."""
        rows = self.data["titles"]
        self.data["titles"] = [rows[0], rows[1], dict(rows[0])]
        self.assert_refuses("release corpus membership differs from the plan")

    def test_a_row_size_must_equal_the_planned_size_as_well_as_the_hash(self) -> None:
        """An image of another size is another image, even with the planned hash."""
        row = self.data["titles"][0]
        row["size_bytes"] = 2
        row["verification"]["size_bytes"] = 2
        self.assert_refuses("release corpus identity differs from the plan")

    def test_a_verification_size_must_be_a_recorded_integer_equal_to_the_row(self) -> None:
        """A missing or boolean size in the verification is refused as unverified, never a crash
        or a match with size 1."""
        row = self.data["titles"][0]
        self.assertEqual(row["size_bytes"], 1)
        row["verification"]["size_bytes"] = True
        self.assert_refuses("release corpus identity is unverified")
        del row["verification"]["size_bytes"]
        self.assert_refuses("release corpus identity is unverified")

    def test_a_copy_or_replacement_must_name_another_row_of_the_corpus(self) -> None:
        """A reference to itself or to a source outside the corpus proves nothing."""
        previous, _ = self.corpus_with_replacement()
        previous["replaced_by"] = previous["source"]
        self.assert_refuses("release corpus has an invalid copy or replacement reference")
        previous["replaced_by"] = "Synthetic missing.iso"
        self.assert_refuses("release corpus has an invalid copy or replacement reference")

    def test_a_copy_or_replacement_must_share_a_real_disc_id(self) -> None:
        """Copies and replacements are of one disc: an empty or different ID is refused."""
        previous, current = self.corpus_with_replacement()
        previous["disc_id"] = current["disc_id"] = ""
        self.assert_refuses("release corpus copy or replacement has a different disc ID")
        previous["disc_id"] = "TEST72001"
        current["disc_id"] = "TEST72999"
        self.assert_refuses("release corpus copy or replacement has a different disc ID")

    def test_a_replacement_must_be_a_different_built_variant(self) -> None:
        """A replacement with the same bytes is a copy, and one replaced by a failed build leaves
        no package to count."""
        previous, current = self.corpus_with_replacement()
        current["outcome"] = "BUILD_FAILED"
        self.assert_refuses("release corpus replacement does not name a different built variant")
        current["outcome"] = "BUILT"
        previous["verification"]["sha1"] = current["verification"]["sha1"]
        self.plan_sources[0]["sha1"] = current["verification"]["sha1"]
        self.assert_refuses("release corpus replacement does not name a different built variant")

    def test_a_copy_of_a_copy_is_refused(self) -> None:
        """A copy must point at a counted disc, not at another copy."""
        previous, _ = self.corpus_with_replacement()
        first = dict(previous, source="Synthetic first copy.iso", outcome="DUPLICATE",
                     duplicate_of=previous["source"])
        second = dict(first, source="Synthetic second copy.iso", duplicate_of=first["source"])
        for copy in (first, second):
            copy.pop("run_settings")
            self.data["titles"].append(copy)
            self.plan_sources.append(dict(self.plan_sources[0], source=copy["source"]))
        self.assert_refuses("release corpus copy does not match its counted source")


def _table_groups(block: str) -> list[list[str]]:
    groups: list[list[str]] = []
    previous_was_row = False
    for line in block.splitlines():
        if line.startswith("|"):
            if not previous_was_row:
                groups.append([])
            groups[-1].append(line)
        previous_was_row = line.startswith("|")
    return groups


def _summary_row(**run_settings: object) -> dict:
    sample = manifest([record("TEST73001", "Settings Probe", "BUILT", frames=1)])
    sample["titles"][0]["run_settings"] = run_settings
    return cast(dict, compat_table.summarize(sample)["settings"][0])


class UnguardedPrivacyTests(unittest.TestCase):
    """Behaviours a mutation survey found nothing guarding: what the guard looks at and says."""

    SECRET = "Zephyr Quartz Lantern"

    def test_each_identifying_field_alone_is_refused_in_the_output(self) -> None:
        """No disc ID, title, file name, working folder, hash or root folder may reach the
        output, whichever field of the input carries it."""
        record_fields = ("disc_id", "title", "source", "source_key", "work_dir", "duplicate_of",
                         "identify_detail")
        cases: list[dict] = [{"titles": [{"outcome": "BUILT", field: self.SECRET}]}
                             for field in record_fields]
        cases += [{"titles": [], key: self.SECRET} for key in ("disc_root", "user_data_root")]
        cases += [{"titles": [{"verification": {key: self.SECRET}}]}
                  for key in ("sha1", "crc32", "redump_name")]
        # A record that is not an object is skipped, but the records after it are still read.
        cases.append({"titles": [None, "odd", {"outcome": "BUILT", "title": self.SECRET}]})
        for source in cases:
            with self.subTest(source=source), self.assertRaises(compat_table.PrivacyError):
                compat_table.check_public(f"Counts only. {self.SECRET}\n", source)

    def test_each_part_of_a_file_name_is_refused_alone(self) -> None:
        """A file name or folder name from the input leaks even without the rest of its path
        or its extension, whichever separator the path uses."""
        cases = (("Folder Alpha/Unrelated Name (Japan).iso",
                  ("Folder Alpha", "Unrelated Name (Japan)", "Unrelated Name (Japan).iso")),
                 ("Folder Beta\\Quartz Ember.iso", ("Folder Beta", "Quartz Ember", "Quartz Ember.iso")),
                 # The stem alone is too short to count, so only the whole file name carries it.
                 ("Dir Name/Abc.iso", ("Abc.iso",)))
        for path, leaks in cases:
            source = {"titles": [{"source": path}]}
            for leak in leaks:
                with self.subTest(source=path, leak=leak), \
                        self.assertRaises(compat_table.PrivacyError):
                    compat_table.check_public(f"Counts only. {leak}\n", source)

    def test_short_and_padded_identifiers_are_still_refused(self) -> None:
        """A four-letter title or one stored with spaces around it still names a disc."""
        for title in ("Flux", "  Zephyr Quartz  "):
            with self.subTest(title=title), self.assertRaises(compat_table.PrivacyError):
                compat_table.check_public(f"Counts only. {title.strip()}\n",
                                          {"titles": [{"title": title}]})

    def test_only_whole_words_count_as_a_leak(self) -> None:
        """A title inside a longer word is not in the output, but the title alone is."""
        source = {"titles": [{"title": "Harbor"}]}
        compat_table.check_public("Harbors Harboring xHarbor", source)
        with self.assertRaises(compat_table.PrivacyError):
            compat_table.check_public("The Harbor.", source)

    def test_the_refusal_never_repeats_what_it_refused(self) -> None:
        """The error is read by the person running the tool and logged: it must not hold the
        private text, the title, the path or the hash it found."""
        source = {"titles": [{"title": self.SECRET}]}
        for text in (self.SECRET, "a" * 40, "C:\\Library\\someone", "ULUS-10041"):
            with self.subTest(text=text):
                with self.assertRaises(compat_table.PrivacyError) as error:
                    compat_table.check_public(f"x {text} y", source)
                self.assertNotIn(self.SECRET, str(error.exception))
                self.assertNotIn(text, str(error.exception))

    def test_text_shaped_like_an_id_a_hash_or_a_path_is_refused_with_no_input(self) -> None:
        """Even with nothing known from the input, a disc ID, a SHA-1 in either case and a
        Windows or network path are refused; ordinary text and URLs are not."""
        empty: dict = {"titles": []}
        for leak in ("ULUS-10041", "NPJH50001", "ab" * 20, "AB" * 20, "C:\\Library\\x",
                     "d:/games/x", "\\\\server\\share"):
            with self.subTest(leak=leak), self.assertRaises(compat_table.PrivacyError):
                compat_table.check_public(f"Counts. {leak}\n", empty)
        compat_table.check_public("Counts. See https://github.com/x/y/issues/308 and a 12-char "
                                  "0123456789ab commit.\n", empty)

    def test_the_published_version_is_a_version_or_nothing(self) -> None:
        """The datafile's version is free text in the input: only a date (with a time) or a
        dotted number is published, never the text around one."""
        for version, expected in (("2026-06-13", "2026-06-13"),
                                  ("2026-06-13 12-30-00", "2026-06-13 12-30-00"),
                                  ("2026-06-13 12:30:00", "2026-06-13 12:30:00"),
                                  ("1.2.3", "1.2.3"), ("2026-06-13 private note", None),
                                  ("1.2 private note", None), ("v1", None), ("", None), (5, None)):
            with self.subTest(version=version):
                sample = manifest([])
                sample["datafile"]["version"] = version
                self.assertEqual(compat_table.summarize(sample)["datafile"]["version"], expected)

    def test_the_cli_checks_the_json_and_the_block_before_writing_either(self) -> None:
        """Each of the two outputs is checked on its own, so a leak in the JSON alone or in
        the block alone stops the run with nothing written."""
        real_summarize, real_render = compat_table.summarize, compat_table.render_markdown
        vocabulary = compat_table.template_words()
        for name, leaky in (
                ("summarize", lambda m, codes=None: dict(real_summarize(m, codes), note="Quiet Harbor")),
                ("render_markdown", lambda s, d: real_render(s, d) + "Quiet Harbor\n")):
            with self.subTest(leak_in=name), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "library-build.json").write_text(json.dumps(SAMPLE), encoding="utf-8")
                with mock.patch.object(compat_table, "template_words", lambda: vocabulary), \
                        mock.patch.object(compat_table, name, leaky), \
                        self.assertRaises(compat_table.PrivacyError):
                    compat_table.main([str(root / "library-build.json"), "--output",
                                       str(root / "out.md"), "--json", str(root / "out.json")])
                self.assertEqual(sorted(path.name for path in root.iterdir()),
                                 ["library-build.json"])

    def test_a_leak_stops_the_run_before_the_document_is_rewritten(self) -> None:
        """With --write-doc, a leak in either output leaves the document's bytes as they were."""
        real_summarize, real_render = compat_table.summarize, compat_table.render_markdown
        vocabulary = compat_table.template_words()
        for name, leaky in (
                ("summarize", lambda m, codes=None: dict(real_summarize(m, codes), note="Quiet Harbor")),
                ("render_markdown", lambda s, d: real_render(s, d) + "Quiet Harbor\n")):
            with self.subTest(leak_in=name), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "library-build.json").write_text(json.dumps(SAMPLE), encoding="utf-8")
                doc = root / "doc.md"
                before = f"Before\n{compat_table.DOC_BEGIN}\nold\n{compat_table.DOC_END}\n".encode()
                doc.write_bytes(before)
                with mock.patch.object(compat_table, "template_words", lambda: vocabulary), \
                        mock.patch.object(compat_table, name, leaky), \
                        self.assertRaises(compat_table.PrivacyError):
                    compat_table.main([str(root / "library-build.json"), "--write-doc", str(doc)])
                self.assertEqual(doc.read_bytes(), before)

    def test_the_date_argument_cannot_carry_text_into_the_document(self) -> None:
        """--date is typed by hand and printed in the summary: only a plain date is accepted."""
        for date in ("2026-10-31 Quiet Harbor", "2026-10-31x", "tomorrow"):
            with self.subTest(date=date), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "library-build.json").write_text(json.dumps(SAMPLE), encoding="utf-8")
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    compat_table.main([str(root / "library-build.json"), "--date", date,
                                       "--output", str(root / "out.md")])
                self.assertFalse((root / "out.md").exists())

    def test_the_summarys_own_words_never_flag_a_disc_named_with_them(self) -> None:
        """A disc named with words the summary itself prints, whichever cause or datafile
        state is shown, is not a leak: the vocabulary covers every cause name and the sentence
        printed when no list was found."""
        vocabulary = compat_table.template_words()
        no_list = manifest([])
        no_list.pop("datafile")
        texts = [compat_table.render_markdown(compat_table.summarize(no_list), "2026-10-31")]
        for code in sorted(compat_table.load_codes()):
            sample = manifest([record("TEST73002", "Probe", "BUILT", frames=1, failure=code)])
            summary = compat_table.summarize(sample)
            texts.append(compat_table.render_markdown(summary, "2026-10-31") + json.dumps(summary))
        for text in texts:
            words = {w for w in re.findall(r"[0-9a-z]+", text.casefold())
                     if not any(character.isdigit() for character in w)}
            self.assertEqual(words - vocabulary, set())

    def test_cause_note_words_allow_export_but_private_names_still_fail(self) -> None:
        """A fixed cause note is public prose even when a disc or folder shares a word.
        A name with another word still identifies the input and must be refused."""
        for cause, note in compat_table.CAUSE_NOTES.items():
            for word in sorted(set(re.findall(r"[a-z]{4,}", note.casefold()))):
                with self.subTest(cause=cause, word=word):
                    sample = manifest([record("TEST73003", word, "BUILT", frames=1,
                                              failure=cause)])
                    sample["titles"][0]["source"] = f"{word}/Synthetic Fixture.iso"
                    summary = compat_table.summarize(sample)
                    block = compat_table.render_markdown(summary, "2026-10-31")
                    self.assertIn(f"`{cause}` ({note})", block)
                    compat_table.check_public(block, sample)
                    compat_table.check_public(json.dumps(summary), sample)
                    private_name = f"{word} Zephyr"
                    sample["titles"][0]["title"] = private_name
                    with self.assertRaises(compat_table.PrivacyError):
                        compat_table.check_public(block + private_name + "\n", sample)


class UnguardedTierRuleTests(unittest.TestCase):
    def test_a_frame_count_of_another_shape_is_not_a_drawn_frame(self) -> None:
        """Only a positive whole number (or the launch saying a frame was submitted) puts a
        disc in the draws-frames tier; a bool, a string, a float or zero does not."""
        for frames in (True, "5", 2.5, -1, 0, None):
            with self.subTest(frames=frames):
                row = record("A", "B", "BUILT")
                row["launch"] = {"presentation": "NO_FRAME_SUBMISSIONS", "frame_submissions": frames}
                self.assertEqual(compat_table.tier_of(row), compat_table.NO_FRAME)
        presented = record("A", "B", "BUILT")
        presented["launch"] = {"presentation": "FRAME_SUBMITTED"}
        self.assertEqual(compat_table.tier_of(presented), compat_table.DRAWS_FRAMES)
        counted = record("A", "B", "BUILT")
        counted["launch"] = {"frame_submissions": 1}
        self.assertEqual(compat_table.tier_of(counted), compat_table.DRAWS_FRAMES)

    def test_run_settings_of_another_shape_count_as_unrecorded(self) -> None:
        """A time of zero, a negative or boolean time, a non-boolean decrypt flag and a commit
        that is not 40 lowercase hex digits are shown as unrecorded, never as given."""
        for key in ("title_timeout_seconds", "launch_timeout_seconds"):
            for value in (0, -5, True, 2.5):
                with self.subTest(key=key, value=value):
                    self.assertIsNone(_summary_row(**{key: value})[key])
            self.assertEqual(_summary_row(**{key: 7})[key], 7)
        not_flags: list[Any] = ["yes", 1, 0, None]
        for value in not_flags:
            with self.subTest(decrypt=value):
                self.assertIsNone(_summary_row(decrypt=value)["decrypt"])
        self.assertIs(_summary_row(decrypt=True)["decrypt"], True)
        self.assertIs(_summary_row(decrypt=False)["decrypt"], False)
        for commit in (COMMIT.upper(), COMMIT + "0", COMMIT[:-1], COMMIT[:-1] + "g", COMMIT + "\n"):
            with self.subTest(commit=commit):
                self.assertIsNone(_summary_row(source_commit=commit)["source_commit"])
        self.assertEqual(_summary_row(source_commit=COMMIT)["source_commit"], COMMIT[:12])

    def test_the_cause_comes_from_the_launch_then_the_record_then_the_identify_error(self) -> None:
        """A disc whose launch names no cause falls back to the record's, a disc that did not
        build to its identify error; an empty or non-text value is no cause, free text is
        counted as other, and a clean launch is none."""
        codes = compat_table.load_codes()
        clean = record("A", "B", "BUILT", frames=1)
        self.assertEqual(compat_table.cause_of(clean, codes), compat_table.NO_CAUSE)
        no_launch = record("A", "B", "BUILT")
        no_launch["failure_class"] = "LAUNCH_TIMEOUT"
        del no_launch["launch"]
        self.assertEqual(compat_table.cause_of(no_launch, codes), "LAUNCH_TIMEOUT")
        blank = record("A", "B", "BUILT", frames=1, failure="")
        self.assertEqual(compat_table.cause_of(blank, codes), compat_table.NO_CAUSE)
        failed = record("A", "B", "BUILD_FAILED")
        failed["failure_class"] = None
        failed["identify_error"] = "ISO_UNSUPPORTED_TITLE"
        self.assertEqual(compat_table.cause_of(failed, codes), "ISO_UNSUPPORTED_TITLE")
        failed["identify_error"] = "Quiet Harbor.iso would not open"
        self.assertEqual(compat_table.cause_of(failed, codes), compat_table.OTHER_CAUSE)
        failed["failure_class"], failed["identify_error"] = "", ""
        self.assertEqual(compat_table.cause_of(failed, codes), compat_table.NO_CAUSE)
        for value in (5, ["COMPILE_FAILED"]):
            with self.subTest(value=value):
                failed["failure_class"], failed["identify_error"] = value, None
                self.assertEqual(compat_table.cause_of(failed, codes), compat_table.NO_CAUSE)

    def test_a_verification_that_is_not_a_known_tier_is_not_checked(self) -> None:
        """An unknown tier name, or a verification that is not an object, counts as not checked."""
        for verification in ({"tier": "BOGUS"}, {"tier": ""}, {}, "text", ["MODIFIED"], None, 5):
            with self.subTest(verification=verification):
                self.assertEqual(compat_table.verification_of({"verification": verification}),
                                 disc_verify.NOT_CHECKED)
        modified = {"verification": {"tier": disc_verify.MODIFIED}}
        self.assertEqual(compat_table.verification_of(modified), disc_verify.MODIFIED)

    def test_summarize_refuses_a_manifest_that_is_not_one_and_skips_odd_records(self) -> None:
        """Another format, a missing or non-list titles value is an error; an empty list is a
        valid empty library; records that are not objects are skipped."""
        bad_manifests: list[Any] = [
            {"format": "other", "titles": []}, {"format": compat_table.MANIFEST_FORMAT},
            {"format": compat_table.MANIFEST_FORMAT, "titles": {"a": 1}},
            {"format": compat_table.MANIFEST_FORMAT, "titles": "text"}, [], None]
        for bad in bad_manifests:
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                compat_table.summarize(bad)
        empty = compat_table.summarize(manifest([]))
        self.assertEqual(empty["counted"], 0)
        self.assertEqual(empty["settings"], [])
        odd = compat_table.summarize(manifest([None, "text", 5, [], record("A", "B", "BUILT")]))  # type: ignore[list-item]
        self.assertEqual(odd["counted"], 1)
        self.assertEqual(odd["left_out"], {"not_built_yet": 0, "copies": 0})

    def test_the_datafile_block_takes_only_whole_numbers_from_an_object(self) -> None:
        """Counts of discs and serials from the input are numbers or nothing, and a datafile
        that is not an object is ignored."""
        nothing = {"version": None, "discs": None, "serials": None}
        for datafile in ("private text", ["x"], None, 5):
            with self.subTest(datafile=datafile):
                sample = manifest([])
                sample["datafile"] = datafile
                self.assertEqual(compat_table.summarize(sample)["datafile"], nothing)
        for value in ("3500 private", True, 3.5, None):
            with self.subTest(value=value):
                sample = manifest([])
                sample["datafile"] = {"discs": value, "serials": value}
                self.assertEqual(compat_table.summarize(sample)["datafile"], nothing)
        sample = manifest([])
        sample["datafile"] = {"discs": 7, "serials": 0}
        self.assertEqual(compat_table.summarize(sample)["datafile"],
                         {"version": None, "discs": 7, "serials": 0})

    def test_causes_and_settings_are_listed_in_a_fixed_order(self) -> None:
        """Rows come by tier (not built first), then the larger count first, then by name, and
        settings with more discs first, so two summaries compare line by line."""
        titles = [record("TEST74001", "Order One", "BUILT", frames=1, failure="LAUNCH_TIMEOUT"),
                  record("TEST74002", "Order Two", "BUILT", frames=0, failure="LAUNCH_TIMEOUT"),
                  record("TEST74003", "Order Three", "BUILD_FAILED",
                         failure="UNSUPPORTED_INSTRUCTION"),
                  record("TEST74004", "Order Four", "BUILD_FAILED", failure="TITLE_TIME_BUDGET"),
                  record("TEST74005", "Order Five", "BUILD_FAILED", failure="COMPILE_FAILED"),
                  record("TEST74006", "Order Six", "BUILD_FAILED", failure="COMPILE_FAILED")]
        titles[0]["run_settings"]["title_timeout_seconds"] = 100
        summary = compat_table.summarize(manifest(titles))
        self.assertEqual([(row["tier"], row["cause"], row["discs"]) for row in summary["causes"]], [
            (compat_table.NOT_BUILT, "COMPILE_FAILED", 2),
            (compat_table.NOT_BUILT, "TITLE_TIME_BUDGET", 1),
            (compat_table.NOT_BUILT, "UNSUPPORTED_INSTRUCTION", 1),
            (compat_table.NO_FRAME, "LAUNCH_TIMEOUT", 1),
            (compat_table.DRAWS_FRAMES, "LAUNCH_TIMEOUT", 1),
        ])
        self.assertEqual([row["discs"] for row in summary["settings"]], [5, 1])
        self.assertEqual(summary["settings"][0]["title_timeout_seconds"], 2400)
        # docs/COMPATIBILITY.md ties the unsupported-instruction stops to #326.
        issues = {row["cause"]: row["issue"] for row in summary["causes"]}
        self.assertEqual(issues["UNSUPPORTED_INSTRUCTION"], 326)


class UnguardedRenderTests(unittest.TestCase):
    def render(self, sample: dict) -> str:
        return str(compat_table.render_markdown(compat_table.summarize(sample), "2026-10-31"))

    def test_the_table_shows_each_count_its_row_total_and_the_column_totals(self) -> None:
        """A reader takes the numbers from this table: each row carries its own total, the last
        row the column totals, and every row of a table has the header's width."""
        block = self.render(SAMPLE)
        self.assertIn("| Does not build | 0 | 0 | 1 | 1 | 2 |", block)
        self.assertIn("| Builds, no frame in its first launch | 0 | 1 | 0 | 0 | 1 |", block)
        self.assertIn("| Draws frames | 2 | 0 | 0 | 0 | 2 |", block)
        self.assertIn("| **Counted** | 2 | 1 | 1 | 1 | 5 |", block)
        groups = _table_groups(block)
        self.assertEqual(len(groups), 2)
        for group in groups:
            for line in group:
                self.assertEqual(line.count("|"), group[0].count("|"), line)

    def test_each_cause_row_links_its_issue_and_the_block_is_closed_by_a_blank_line(self) -> None:
        """The issue column is a link or, for a cause without an issue of its own, "none"; the
        rows for no cause and an unlisted one say so in words, and the block ends with its
        marker after a blank line."""
        block = self.render(SAMPLE)
        self.assertIn("[#326](https://github.com/Jstar269/nakagawa-recomp/issues/326)",
                      self.render(manifest([record("TEST75001", "Link Probe", "BUILD_FAILED",
                                                   failure="UNSUPPORTED_INSTRUCTION")])))
        self.assertIn("| `UNSUPPORTED_IMPORT` | 1 | [#6266](https://github.com/Jstar269/"
                      "nakagawa-recomp/issues/6266) |", block)
        self.assertIn("| `COMPILE_FAILED` | 1 | none |", block)
        self.assertTrue(block.startswith(compat_table.DOC_BEGIN + "\n"))
        self.assertTrue(block.endswith(f"\n\n{compat_table.DOC_END}\n"))
        clean = self.render(manifest([record("TEST75002", "Clean Probe", "BUILT", frames=1)]))
        self.assertIn("| Draws frames | none named | 1 | none |", clean)
        self.assertIn("| Draws frames | other | 1 | none |", self.render(manifest([
            record("TEST75003", "Other Probe", "BUILT", frames=1, failure="NOT_A_FAILURE_CODE")])))

    def test_the_datafile_and_copy_sentences_follow_the_counts(self) -> None:
        """No list (or zero discs) says every disc is not checked; zero serials says unknown
        is not modified; an unusable version prints as unknown; the copy count is singular
        only for one."""
        for discs in (0, None):
            with self.subTest(discs=discs):
                sample = manifest([])
                sample["datafile"]["discs"] = discs
                block = self.render(sample)
                self.assertIn("No Redump list was found for this run", block)
                self.assertNotIn("compared each whole image", block)
        for serials in (0, None):
            with self.subTest(serials=serials):
                sample = manifest([])
                sample["datafile"].update(serials=serials, version="a private note")
                block = self.render(sample)
                self.assertIn("(3,500 discs, version unknown)", block)
                self.assertIn("A lone fan translation counts as **Unknown**", block)
        copies = {0: "0 copies of a disc", 1: "1 copy of a disc", 2: "2 copies of a disc"}
        for count, words in copies.items():
            with self.subTest(copies=count):
                duplicates = [record(f"TEST7600{n}", f"Copy {n}", "DUPLICATE") for n in range(count)]
                self.assertIn(words, self.render(manifest(duplicates)))

    def test_the_settings_sentence_names_every_row_once(self) -> None:
        def row(discs: int, **known: Any) -> dict[str, Any]:
            return {"title_timeout_seconds": None, "launch_timeout_seconds": None, "source_commit": None,
                    "decrypt": None, "discs": discs, **known}

        unrecorded = "the Nakagawa version, the time limit and the launch time weren't recorded"
        times = "with an unrecorded time budget and an unrecorded launch time"
        for rows, sentence in (
            ([row(5, source_commit="abc1234", title_timeout_seconds=1200, launch_timeout_seconds=60), row(3)],
             "5 discs run at commit `abc1234`, with a 1200 s time budget per disc and a 60 s first launch; "
             f"for 3 other discs, {unrecorded}."),
            ([row(3), row(1, source_commit="abc1234")],
             f"For 3 of them, {unrecorded}; 1 disc run at commit `abc1234`, {times}."),
            ([row(2, decrypt=True), row(1)],
             f"2 discs run at an unrecorded commit, {times}, decrypting each disc's program; for 1 other disc, {unrecorded}."),
        ):
            with self.subTest(sentence):
                self.assertEqual(compat_table._settings_sentence(rows).split(" These discs")[0], sentence)

    def test_the_settings_sentence_compares_only_when_settings_differ(self) -> None:
        """One setting is not followed by the 'compare row by row' warning, and an empty
        library says no disc was counted."""
        self.assertNotIn("not all run with the same settings", self.render(SAMPLE))
        self.assertIn("No disc was counted.", self.render(manifest([])))
        # One disc that did not build: it was run, and the sentence counts it as one disc run.
        failed = self.render(manifest([record("TEST76001", "Lone", "BUILD_FAILED",
                                               failure="BUILD_FAILED")]))
        self.assertIn("1 disc image counted. 1 disc run at", failed)
        self.assertNotIn(" built from ", failed)


class UnguardedDocumentTests(unittest.TestCase):
    def test_the_document_block_is_replaced_only_between_two_ordered_markers(self) -> None:
        """A document missing either marker, or with them reversed, is refused rather than
        spliced at a wrong place, and the end marker is not repeated."""
        begin, end = compat_table.DOC_BEGIN, compat_table.DOC_END
        block = f"{begin}\nnew\n{end}\n"
        for document in (f"Before\n{end}\nAfter\n", f"Before\n{begin}\nAfter\n", "Nothing\n",
                         f"{end}\n{begin}\n"):
            with self.subTest(document=document), self.assertRaises(ValueError):
                compat_table.replace_doc_block(document, block)
        text = compat_table.replace_doc_block(f"Before\n{begin}\nold\n{end}\nAfter\n", block)
        self.assertEqual(text, f"Before\n{begin}\nnew\n{end}\nAfter\n")


class UnguardedCliTests(unittest.TestCase):
    def setUp(self) -> None:
        tree = tempfile.TemporaryDirectory()
        self.addCleanup(tree.cleanup)
        self.root = Path(tree.name)
        self.source = self.root / "library-build.json"
        self.write(SAMPLE)

    def write(self, data: dict) -> None:
        self.source.write_text(json.dumps(data), encoding="utf-8")

    def run_cli(self, *args: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                code = compat_table.main([str(self.source), *args])
            except SystemExit as stop:
                code = stop.code if isinstance(stop.code, int) else 1
        return code, out.getvalue(), err.getvalue()

    def test_the_cli_refuses_a_manifest_as_its_own_plan_or_document(self) -> None:
        """The manifest is private input: it is not a plan, and it is not the document written."""
        before = self.source.read_bytes()
        code, _, error = self.run_cli("--release-plan", str(self.source))
        self.assertEqual(code, 2)
        self.assertIn("the release plan must be separate from its manifest", error)
        code, _, _ = self.run_cli("--write-doc", str(self.source))
        self.assertEqual(code, 2)
        self.assertEqual(self.source.read_bytes(), before)

    def test_an_unreadable_release_plan_is_a_clean_refusal(self) -> None:
        """A plan that is not JSON, or does not exist, stops with the usage error, not a trace."""
        plan = self.root / "plan.json"
        plan.write_text("{not json", encoding="utf-8")
        for path in (plan, self.root / "missing.json"):
            with self.subTest(path=path.name):
                code, _, error = self.run_cli("--release-plan", str(path), "--output",
                                              str(self.root / "out.md"))
                self.assertEqual(code, 2)
                self.assertIn("cannot read the private release plan", error)
                self.assertFalse((self.root / "out.md").exists())

    def test_the_date_comes_from_the_manifest_or_falls_back_to_today(self) -> None:
        """A ten-character update time names the date; a shorter or missing one falls back to
        the current UTC date, never to a malformed one."""
        for updated in ("2026-10-31", "2026-10-31T00:00:00Z"):
            with self.subTest(updated=updated):
                data = json.loads(json.dumps(SAMPLE))
                data["updated_at"] = updated
                self.write(data)
                self.assertIn("Whole library, 2026-10-31:", self.run_cli()[1])
        unusable: list[Any] = ["2026", None, 20261031]
        for updated in unusable:
            with self.subTest(updated=updated):
                data = json.loads(json.dumps(SAMPLE))
                data["updated_at"] = updated
                self.write(data)
                code, out, _ = self.run_cli()
                self.assertEqual(code, 0)
                self.assertRegex(out, r"Whole library, [0-9]{4}-[0-9]{2}-[0-9]{2}: ")

    def test_files_are_written_with_unix_newlines_and_the_block_goes_to_stdout_alone(self) -> None:
        """The written files end in a newline with no carriage returns on any host, and the
        block is printed only when no file was asked for."""
        code, out, _ = self.run_cli("--output", str(self.root / "out.md"), "--json",
                                    str(self.root / "out.json"))
        self.assertEqual((code, out), (0, ""))
        for name in ("out.md", "out.json"):
            data = (self.root / name).read_bytes()
            self.assertTrue(data.endswith(b"\n"), name)
            self.assertNotIn(b"\r", data, name)
        for flag in ("--output", "--json"):
            with self.subTest(flag=flag):
                self.assertEqual(self.run_cli(flag, str(self.root / "again"))[1], "")
        code, out, _ = self.run_cli()
        self.assertEqual(code, 0)
        self.assertEqual(out, (self.root / "out.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
