#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import copy
import io
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

try:
    import flight_diff
    import json_schema_subset
except ModuleNotFoundError:
    from tools import flight_diff, json_schema_subset

ROOT = Path(__file__).resolve().parent.parent


def make_bundle(events, *, recorded=None, dropped=0, terminal_reason="exit",
                terminal_sequence=None, terminal_kind=0, terminal_arg0=0, version=1,
                triggers=None):
    if recorded is None:
        recorded = len(events) + dropped
    if terminal_sequence is None:
        terminal_sequence = events[-1]["sequence"] if events else 0
    if triggers is None:
        # validate_bundle pins fired to the terminal reason: a trigger-fired
        # bundle terminates at its trigger, an untriggered one at exit.
        triggers = {"first_fatal": True, "first_unsupported_nid": True,
                    "fired": 1 if terminal_reason != "exit" else 0}
    if version >= 3:
        build = {
            "compiler": "gcc",
            "source_date_epoch": 1758742400,
            "build_id": "0123456789abcdef0123456789abcdef01234567",
            "pointer_bits": 64,
        }
    else:
        build = {
            "compiler": "gcc",
            "compiled_date": "Sep 24 2026",
            "compiled_time": "12:34:56",
            "pointer_bits": 64,
        }
    return {
        "schema_version": version,
        "runtime": {"name": "nakagawa-recomp", "cpu_state_abi": 3},
        "build": build,
        "recorder": {
            "enabled_classes": ["hle", "unsupported", "sched", "prx", "fault", "fatal", "media"]
            + (["ge", "present"] if version >= 4 else []),
            "limit": 4,
            "recorded": recorded,
            "dropped": dropped,
            "triggers": triggers,
        },
        "terminal": {
            "reason": terminal_reason,
            "sequence": terminal_sequence,
            "kind": terminal_kind,
            "arg0": terminal_arg0,
        },
        "events": events,
    }


def event(sequence, event_class, kind=1, arg0=0, arg1=0, arg2=0, arg3=0, version=1,
          arguments=None, return_value=None):
    record = {
        "schema_version": version,
        "sequence": sequence,
        "class": event_class,
        "kind": kind,
        "arg0": arg0,
        "arg1": arg1,
        "arg2": arg2,
        "arg3": arg3,
    }
    if arguments is not None:
        record["arguments"] = list(arguments)
        record["return_value"] = return_value
    return record


class ComparabilityContractTests(unittest.TestCase):
    """The #320 comparator contract: MATCH only for comparable, agreeing pairs.

    Every bundle below is individually schema-valid; the point is that validity
    alone must not decide MATCH. The three-way outcome model is MATCH /
    DIVERGENCE / INCOMPARABLE plus the pre-existing error path for malformed
    bundles, and the CLI maps them to exit codes 0 / 1 / 3 / 2.
    """

    def _comparable_pair(self):
        baseline = make_bundle(
            [event(1, "sched", kind=3, arg1=0x110, version=3),
             event(2, "hle", arg0=0x293B45B8, arg1=0x110, arg2=0x08800000, arg3=0x08800008,
                   version=3, arguments=[7, 0, 0, 0], return_value=0x110),
             event(3, "prx", kind=6, arg0=0x08900000, arg2=0x08900100, version=3)],
            version=3,
        )
        return baseline, copy.deepcopy(baseline)

    def test_identical_fully_retained_bundles_match(self):
        baseline, candidate = self._comparable_pair()
        self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, "sequence"))

    def test_differing_build_identities_still_compare(self):
        baseline, candidate = self._comparable_pair()
        candidate["build"]["build_id"] = "fedcba9876543210fedcba9876543210fedcba98"
        candidate["build"]["source_date_epoch"] = 1000000000
        candidate["build"]["compiler"] = "clang"
        self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, "sequence"))

    def test_differing_recorder_limit_with_no_drops_still_compares(self):
        baseline, candidate = self._comparable_pair()
        candidate["recorder"]["limit"] = 4096
        self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, "sequence"))

    def test_cli_reports_both_identities_on_match(self):
        baseline, candidate = self._comparable_pair()
        candidate["build"]["build_id"] = "fedcba9876543210fedcba9876543210fedcba98"
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH:", result.stdout)
        self.assertIn("identity baseline:", result.stdout)
        self.assertIn("identity candidate:", result.stdout)
        self.assertIn("fedcba98", result.stdout)

    def test_dropped_history_never_matches(self):
        baseline, candidate = self._comparable_pair()
        for bundle in (baseline, candidate):
            # Same retained events, same dropped count, same limit: the windows
            # are aligned but each side's dropped events came from a different
            # execution. Sequences 3..5 retained of 5 recorded, limit 3.
            bundle["recorder"]["dropped"] = 2
            bundle["recorder"]["recorded"] = 5
            bundle["recorder"]["limit"] = 3
            for item in bundle["events"]:
                item["sequence"] += 2
            bundle["terminal"]["sequence"] = 5
        for align in ("sequence", "class"):
            with self.subTest(align=align):
                with self.assertRaises(flight_diff.BundleIncomparable) as caught:
                    flight_diff.diff_bundles(baseline, candidate, align)
                self.assertTrue(
                    any("dropped" in reason for reason in caught.exception.reasons)
                )

    def test_dropped_history_violating_coverage_arithmetic_is_malformed(self):
        # The truncation invariant pins dropped to recorded - min(recorded,
        # limit); a bundle claiming a different dropped count does not describe
        # a ring-buffer capture at all, so it is an error, not INCOMPARABLE.
        # recorded 5 at limit 4 would permit dropped 1, so claim 2.
        baseline, candidate = self._comparable_pair()
        candidate["recorder"]["recorded"] = 5
        candidate["recorder"]["dropped"] = 2
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "dropped must equal"):
            flight_diff.diff_bundles(baseline, candidate, "sequence")

    def test_incompatible_enabled_class_coverage_never_matches(self):
        baseline, candidate = self._comparable_pair()
        # The narrower candidate stays individually valid: sched-only classes
        # and two retained sched events with contiguous sequences.
        candidate["recorder"]["enabled_classes"] = ["sched"]
        candidate["events"] = [event(1, "sched", arg0=1, version=3),
                               event(2, "sched", arg0=2, version=3)]
        candidate["recorder"]["recorded"] = 2
        candidate["terminal"]["sequence"] = 2
        for align in ("sequence", "class"):
            with self.subTest(align=align):
                with self.assertRaises(flight_diff.BundleIncomparable) as caught:
                    flight_diff.diff_bundles(baseline, candidate, align)
                self.assertTrue(
                    any("classes" in reason for reason in caught.exception.reasons)
                )

    def test_incompatible_trigger_policy_never_matches(self):
        baseline, candidate = self._comparable_pair()
        baseline["recorder"]["triggers"]["first_unsupported_nid"] = False
        candidate["recorder"]["triggers"]["first_fatal"] = False
        with self.assertRaises(flight_diff.BundleIncomparable) as caught:
            flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertTrue(any("trigger" in reason for reason in caught.exception.reasons))

    def test_triggered_bundles_with_identical_policy_stay_comparable(self):
        # A fired trigger is an outcome field, not part of the armed policy, so
        # it never blocks a comparison. A *differing* fired value is in fact
        # unreachable through the public API: validate_bundle pins fired to
        # "reason != exit", so any pair that differs in fired also differs in
        # terminal reason and diverges there instead (see the terminal-reason
        # test below). What is reachable -- and asserted here -- is a triggered
        # pair that shares the armed policy and diverges only in terminal kind.
        baseline = make_bundle(
            [event(1, "fatal", arg0=1, version=3)],
            terminal_reason="fatal",
            terminal_sequence=1,
            version=3,
        )
        candidate = copy.deepcopy(baseline)
        candidate["terminal"] = {
            "reason": "fatal", "sequence": 1, "kind": 11, "arg0": 7,
        }
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "terminal kind")

    def test_truncated_tail_reports_terminal_divergence(self):
        # A run that stopped earlier (e.g. fatal on event 2) compared to a run that kept going (exit on event 3)
        # with identical shared events (1..2) must report a terminal divergence, not a sequence event divergence.
        baseline = make_bundle(
            [event(1, "sched", arg0=1, version=3),
             event(2, "hle", arg0=2, version=3, arguments=[7, 0, 0, 0], return_value=None),
             event(3, "prx", arg0=3, version=3)],
            version=3,
        )
        candidate = make_bundle(
            [event(1, "sched", arg0=1, version=3),
             event(2, "hle", arg0=2, version=3, arguments=[7, 0, 0, 0], return_value=None)],
            terminal_reason="fatal",
            terminal_sequence=2,
            version=3,
        )
        candidate["recorder"]["triggers"]["fired"] = 1

        for align in ("sequence", "class"):
            with self.subTest(align=align):
                divergence = flight_diff.diff_bundles(baseline, candidate, align)
                self.assertIsNotNone(divergence)
                self.assertEqual(divergence[0], "terminal reason")
                self.assertEqual(divergence[1]["reason"], "exit")
                self.assertEqual(divergence[2]["reason"], "fatal")

    def test_same_events_different_terminal_semantics_diverge(self):
        baseline, candidate = self._comparable_pair()
        # Both terminals must be individually valid: a fatal outcome pairs with
        # a fired trigger, an exit outcome with an unfired one.
        candidate["terminal"] = {"reason": "fatal", "sequence": 3, "kind": 11, "arg0": 5}
        candidate["recorder"]["triggers"]["fired"] = 1
        for align in ("sequence", "class"):
            with self.subTest(align=align):
                divergence = flight_diff.diff_bundles(baseline, candidate, align)
                self.assertIsNotNone(divergence)
                self.assertEqual(divergence[0], "terminal reason")
                self.assertEqual(divergence[1]["reason"], "exit")
                self.assertEqual(divergence[2]["reason"], "fatal")

    def test_terminal_kind_and_arg0_divergences_are_named(self):
        baseline, candidate = self._comparable_pair()
        candidate["terminal"]["kind"] = 13
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertEqual(divergence[0], "terminal kind")
        baseline2, candidate2 = self._comparable_pair()
        candidate2["terminal"]["arg0"] = 9
        divergence = flight_diff.diff_bundles(baseline2, candidate2, "sequence")
        self.assertEqual(divergence[0], "terminal arg0")

    def test_exit_after_one_more_event_diverges_at_the_terminal(self):
        prefix = [event(1, "sched", kind=3, arg1=0x110, version=3)]
        baseline = make_bundle(prefix, version=3)
        candidate = make_bundle(prefix + [event(2, "sched", kind=3, arg0=0x110, arg1=0x111, version=3)], version=3)
        for align in ("sequence", "class"):
            with self.subTest(align=align):
                divergence = flight_diff.diff_bundles(baseline, candidate, align)
                self.assertIsNotNone(divergence)
                self.assertEqual(divergence[1:], (baseline["terminal"], candidate["terminal"]))

    def test_changed_hle_call_site_diverges(self):
        baseline, candidate = self._comparable_pair()
        candidate["events"][1]["arg2"] = 0x08800004
        for align in ("sequence", "class"):
            with self.subTest(align=align):
                divergence = flight_diff.diff_bundles(baseline, candidate, align)
                self.assertIsNotNone(divergence)
                self.assertEqual(divergence[1:], (baseline["events"][1], candidate["events"][1]))

    def test_cli_names_a_terminal_divergence_without_a_traceback(self):
        # A terminal is a block, not an event: the report names the field and prints both
        # terminals, and never runs the event identity lines over them.
        baseline, candidate = self._comparable_pair()
        candidate["terminal"]["arg0"] = 9
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: terminal arg0", result.stdout)
        self.assertEqual(result.stderr, "")

    def test_unfinished_running_capture_is_a_terminal_divergence(self):
        # A running terminal is only schema-valid beside a fired trigger (the
        # validator's own pairing): a mid-run snapshot dump whose run went on.
        baseline, candidate = self._comparable_pair()
        for bundle in (baseline, candidate):
            bundle["recorder"]["triggers"]["fired"] = 1
        baseline["terminal"] = {"reason": "running", "sequence": 0, "kind": 0, "arg0": 0}
        candidate["terminal"] = {"reason": "fatal", "sequence": 3, "kind": 11, "arg0": 5}
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "terminal reason")
        self.assertEqual(divergence[1]["reason"], "running")
        self.assertEqual(divergence[2]["reason"], "fatal")

    def test_same_events_same_running_terminal_can_match(self):
        baseline, candidate = self._comparable_pair()
        for bundle in (baseline, candidate):
            bundle["recorder"]["triggers"]["fired"] = 1
            bundle["terminal"] = {"reason": "running", "sequence": 0, "kind": 0, "arg0": 0}
        self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, "sequence"))

    def test_schema_version_mismatch_is_incomparable(self):
        baseline, candidate = self._comparable_pair()
        candidate = make_bundle(
            [event(1, "sched", arg0=1, version=2),
             event(2, "hle", arg0=2, version=2, arguments=[7, 0, 0, 0],
                   return_value=None),
             event(3, "prx", arg0=3, version=2)],
            version=2,
        )
        with self.assertRaises(flight_diff.BundleIncomparable) as caught:
            flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertTrue(any("schema versions" in reason for reason in caught.exception.reasons))

    def test_runtime_block_mismatch_is_flagged_by_comparability(self):
        # The schema pins both runtime fields, so two schema-valid bundles can
        # never disagree here; the check is defense-in-depth for validators
        # that do not see the schema, and is asserted on the raw reasoning
        # function with minimal hand-built record shapes.
        left = {"schema_version": 3,
                "runtime": {"name": "nakagawa-recomp", "cpu_state_abi": 3},
                "recorder": {"enabled_classes": ["sched"], "dropped": 0,
                             "triggers": {"first_fatal": True,
                                          "first_unsupported_nid": True,
                                          "fired": 0}},
                "terminal": {"reason": "exit"}}
        right = {**left, "runtime": {"name": "nakagawa-recomp", "cpu_state_abi": 4}}
        reasons = flight_diff._comparability_reasons(left, right)
        self.assertTrue(any("runtime" in reason for reason in reasons))

    ACE_LINE = "v1;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off"

    def test_ace_mode_bundle_is_never_comparable(self):
        # An Ace Mode run (src/rt/ace.h) carries runtime.enhancements. It is refused
        # against an authentic bundle and against another, identical Ace bundle (C6).
        baseline, candidate = self._comparable_pair()
        self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, "sequence"))
        ace = copy.deepcopy(candidate)
        ace["runtime"]["enhancements"] = {"ace": self.ACE_LINE}
        with self.assertRaises(flight_diff.BundleIncomparable) as caught:
            flight_diff.diff_bundles(baseline, ace, "sequence")
        self.assertTrue(any("enhanced run" in reason for reason in caught.exception.reasons))
        twin = copy.deepcopy(ace)
        with self.assertRaises(flight_diff.BundleIncomparable) as caught:
            flight_diff.diff_bundles(ace, twin, "sequence")
        self.assertEqual(
            sum("enhanced run" in reason for reason in caught.exception.reasons), 2)
        result = self._run_cli(ace, twin)
        self.assertEqual(result.returncode, flight_diff.EXIT_INCOMPARABLE, result.stdout)
        self.assertIn("not authentic evidence", result.stdout)

    def test_ace_mode_block_is_schema_valid_and_closed(self):
        _, candidate = self._comparable_pair()
        ace = copy.deepcopy(candidate)
        ace["runtime"]["enhancements"] = {"ace": self.ACE_LINE}
        flight_diff.validate_bundle(ace)
        # A line past the 95 characters the field used to keep: every optional key on (#2051's depth=32
        # alone takes an Enhanced line to 97, #2073's ssaa=4 to 100). The recorder keeps ACE_SPEC_MAX - 1
        # characters (its field is declared with ACE_SPEC_MAX, which ace-selftest checks against the
        # longest line the key table formats), and the schema allows as many.
        long_line = ("v1;tier=ace;af=16;text=on;readout=off;notice=on;wide=fill;smooth=x2;sas=sinc;tess=4;"
                     "twin=off;mips=on;stick=126;load=fast;depth=32;ssaa=4;peak=limit;glyphs=on;texpack=on;"
                     "cull=on")
        self.assertGreater(len(long_line), 95)
        ace["runtime"]["enhancements"] = {"ace": long_line}
        flight_diff.validate_bundle(ace)
        header = (ROOT / "src" / "rt" / "ace.h").read_text(encoding="utf-8")
        spec_max = int(re.search(r"^#define ACE_SPEC_MAX (\d+)\b", header, re.MULTILINE).group(1))
        recorder = (ROOT / "src" / "rt" / "flight_recorder.c").read_text(encoding="utf-8")
        self.assertRegex(recorder, r"(?m)^static char s_flight_ace\[ACE_SPEC_MAX\];")
        self.assertRegex(recorder, r'(?m)^#include "ace\.h"')
        schema = json.loads(flight_diff.SCHEMA_PATH.read_text(encoding="utf-8"))
        ace_schema = schema["properties"]["runtime"]["properties"]["enhancements"]["properties"]["ace"]
        self.assertEqual(ace_schema["maxLength"], spec_max - 1)
        self.assertLess(len(long_line), spec_max)
        ace["runtime"]["enhancements"] = {"ace": "v1;af=0" + ";x=1" * ((spec_max - 1 - 7) // 4)}
        flight_diff.validate_bundle(ace)
        # The presentation upscaler's stamp, alone or beside Ace Mode's line (#1273).
        # ... and the movie upscaler's (SR_MOVIE_UPSCALE), alone or with the presentation upscaler's:
        # such a bundle is an enhanced run (incomparable), never a malformed one.
        goods = [{"present_upscale": stamp} for stamp in
                 ("fsr1", "movie-fsr1", "movie-anime4k", "fsr1+movie-fsr1", "fsr1+movie-anime4k")]
        for good in (*goods, {"ace": self.ACE_LINE, "present_upscale": "fsr1"}):
            upscaled = copy.deepcopy(candidate)
            upscaled["runtime"]["enhancements"] = good
            flight_diff.validate_bundle(upscaled)
            with self.assertRaises(flight_diff.BundleIncomparable):
                flight_diff.diff_bundles(candidate, upscaled, "sequence")
        for bad in ({"ace": "off"}, {"ace": self.ACE_LINE, "extra": 1}, {},
                    {"present_upscale": "bilinear"}, {"present_upscale": "off"},
                    {"present_upscale": "movie-off"}, {"present_upscale": "anime4k"},
                    {"present_upscale": "fsr1+fsr1"}):
            broken = copy.deepcopy(candidate)
            broken["runtime"]["enhancements"] = bad
            with self.assertRaises(ValueError):
                flight_diff.validate_bundle(broken)

    def test_timing_package_block_is_schema_valid_and_never_comparable(self):
        # A run whose timing package is active (#3946, src/rt/recomp.h
        # sr_timing_package_activate) carries the package's id, alone or beside the other
        # stamps. It is an enhanced run (incomparable), never a malformed one.
        _, candidate = self._comparable_pair()
        longest = "a" + "-" * 63
        for good in ({"timing": "synth.timing.60hz"}, {"timing": longest},
                     {"ace": self.ACE_LINE, "present_upscale": "fsr1", "timing": "synth.timing.60hz"}):
            with self.subTest(good=good):
                timed = copy.deepcopy(candidate)
                timed["runtime"]["enhancements"] = good
                flight_diff.validate_bundle(timed)
                with self.assertRaises(flight_diff.BundleIncomparable):
                    flight_diff.diff_bundles(candidate, timed, "sequence")
        for bad in ({"timing": ""}, {"timing": "Synth"}, {"timing": "-synth"}, {"timing": longest + "a"},
                    {"timing": "synth timing"}, {"timing": 1}):
            with self.subTest(bad=bad):
                broken = copy.deepcopy(candidate)
                broken["runtime"]["enhancements"] = bad
                with self.assertRaises(ValueError):
                    flight_diff.validate_bundle(broken)
        # The recorder keeps the longest id whole: 64 characters and the terminator.
        recorder = (ROOT / "src" / "rt" / "flight_recorder.c").read_text(encoding="utf-8")
        self.assertRegex(recorder, r"(?m)^static char s_flight_timing\[65\];")

    def test_applied_cheats_stamp_is_valid_and_never_comparable(self):
        _, clean = self._comparable_pair()
        for stamps in ({"cheats_applied": True},
                       {"ace": self.ACE_LINE, "present_upscale": "fsr1",
                        "timing": "synth.timing.60hz", "cheats_applied": True}):
            with self.subTest(stamps=stamps):
                cheated = copy.deepcopy(clean)
                cheated["runtime"]["enhancements"] = stamps
                flight_diff.validate_bundle(cheated)
                with self.assertRaisesRegex(flight_diff.BundleIncomparable, "cheats_applied"):
                    flight_diff.diff_bundles(clean, cheated, "sequence")
        for value in (False, 1, "true"):
            with self.subTest(value=value):
                invalid = copy.deepcopy(clean)
                invalid["runtime"]["enhancements"] = {"cheats_applied": value}
                with self.assertRaises(ValueError):
                    flight_diff.validate_bundle(invalid)

    def test_ace_line_limit_is_the_parsers_limit(self):
        # The bundle keeps any line the runtime accepts (#2050): ace_parse refuses a
        # line of ACE_SPEC_MAX characters or more, flight_recorder.c stores the line
        # in a buffer of ACE_SPEC_MAX bytes, so the schema's maxLength is ACE_SPEC_MAX - 1.
        header = (ROOT / "src" / "rt" / "ace.h").read_text(encoding="utf-8")
        match = re.search(r"^#define ACE_SPEC_MAX (\d+)\b", header, re.MULTILINE)
        self.assertIsNotNone(match, "ACE_SPEC_MAX not found in src/rt/ace.h")
        spec_max = int(match.group(1))
        schema = json.loads(
            (ROOT / "assets" / "flight_recorder_schema.json").read_text(encoding="utf-8"))
        ace_schema = schema["properties"]["runtime"]["properties"]["enhancements"][
            "properties"]["ace"]
        self.assertEqual(ace_schema["maxLength"], spec_max - 1)
        recorder = (ROOT / "src" / "rt" / "flight_recorder.c").read_text(encoding="utf-8")
        self.assertIn("static char s_flight_ace[ACE_SPEC_MAX];", recorder)   # ace.h's, spec_max

        _, candidate = self._comparable_pair()

        def bundle_with(line):
            ace = copy.deepcopy(candidate)
            ace["runtime"]["enhancements"] = {"ace": line}
            return ace

        # The longest line, built as ace_longest_line builds it from ace.c's key table
        # (each key at its longest value), so a part that adds a key moves it here too;
        # then a line padded to the limit with a later key whose name carries a digit.
        ace_c = (ROOT / "src" / "rt" / "ace.c").read_text(encoding="utf-8")
        table = re.search(r"\} k_ace_keys\[\] = \{(.*?)\n\};", ace_c, re.S)
        assert table is not None
        rows = re.findall(r'\{"([a-z][a-z0-9]*)", ACE_KEY_[A-Z0-9_]+, [01], "([a-z0-9:_,]+)"\}',
                          table.group(1))
        self.assertEqual(len(rows), table.group(1).count("ACE_KEY_"),
                         "every key table row names its longest value")
        longest_now = "v1" + "".join(f";{name}={value}" for name, value in rows)
        flight_diff.validate_bundle(bundle_with(longest_now))
        # Fixed Picture shape values carry a colon (e.g. wideshape=21:9, #4966); values
        # outside the widened set (space, uppercase) stay refused.
        flight_diff.validate_bundle(bundle_with(self.ACE_LINE + ";wideshape=21:9"))
        for bad in (self.ACE_LINE + ";wideshape=21 9", self.ACE_LINE + ";wideshape=21A9"):
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    flight_diff.validate_bundle(bundle_with(bad))
        pad = spec_max - 1 - len(longest_now) - len(";s2d=")
        self.assertGreater(pad, 0)
        at_limit = longest_now + ";s2d=" + "a" * pad
        self.assertEqual(len(at_limit), spec_max - 1)
        flight_diff.validate_bundle(bundle_with(at_limit))
        with self.assertRaises(ValueError):
            flight_diff.validate_bundle(bundle_with(at_limit + "a"))

    def test_incomparability_reasons_are_cumulative(self):
        baseline, candidate = self._comparable_pair()
        candidate["recorder"]["enabled_classes"] = ["sched", "hle", "prx"]
        # baseline: one event slid out of a limit-3 ring, recorded 4, kept 2..4.
        baseline["recorder"]["limit"] = 3
        baseline["recorder"]["dropped"] = 1
        baseline["recorder"]["recorded"] = 4
        for item in baseline["events"]:
            item["sequence"] += 1
        baseline["terminal"]["sequence"] = 4
        with self.assertRaises(flight_diff.BundleIncomparable) as caught:
            flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertGreaterEqual(len(caught.exception.reasons), 2)

    def test_first_event_divergence_is_still_reported_first(self):
        baseline, candidate = self._comparable_pair()
        candidate["events"][2]["arg2"] = 0x08900104
        candidate["terminal"]["arg0"] = 9  # would also diverge; events win
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[1:], (baseline["events"][2], candidate["events"][2]))

    def test_cli_distinguishes_incomparable_from_error_and_divergence(self):
        baseline, candidate = self._comparable_pair()
        # The incomparable candidate stays individually valid: only its enabled
        # classes differ, and its retained events all belong to them.
        candidate["recorder"]["enabled_classes"] = ["sched"]
        candidate["events"] = [event(1, "sched", arg0=1, version=3),
                               event(2, "sched", arg0=2, version=3),
                               event(3, "sched", arg0=3, version=3)]
        divergent = copy.deepcopy(baseline)
        divergent["events"][0]["arg0"] = 0x55
        malformed = copy.deepcopy(baseline)
        malformed["recorder"]["recorded"] = 99  # breaks retained+dropped
        incomparable = self._run_cli(baseline, candidate)
        divergence = self._run_cli(baseline, divergent)
        error = self._run_cli(baseline, malformed)
        self.assertEqual(incomparable.returncode, 3, incomparable.stdout)
        self.assertIn("INCOMPARABLE:", incomparable.stdout)
        self.assertIn("enabled event classes differ", incomparable.stdout)
        self.assertEqual(divergence.returncode, 1, divergence.stdout)
        self.assertIn("DIVERGENCE: sequence 1", divergence.stdout)
        self.assertEqual(error.returncode, 2, error.stderr)
        self.assertIn("error:", error.stderr)

    def test_cli_scopes_a_match_to_the_enabled_classes(self):
        # The MATCH line and the printed class list are what keep the verdict
        # readable as "these captured events and outcomes agree", not "the two
        # builds are equivalent".
        baseline, candidate = self._comparable_pair()
        for bundle in (baseline, candidate):
            bundle["recorder"]["enabled_classes"] = ["sched", "hle", "prx"]
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH:", result.stdout)
        self.assertIn("enabled classes: sched, hle, prx", result.stdout)
        self.assertIn("agrees on these enabled classes and the terminal outcome",
                      result.stdout)

    def _run_cli(self, left, right) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            left_path = temp_path / "left.json"
            right_path = temp_path / "right.json"
            left_path.write_text(json.dumps(left), encoding="utf-8")
            right_path.write_text(json.dumps(right), encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"),
                 str(left_path), str(right_path)],
                capture_output=True, text=True, check=False,
            )


class GePresentFlightTests(unittest.TestCase):
    def _display_bundle(self):
        bundle = make_bundle(
            [
                event(1, "ge", kind=25, arg0=0x08900000, arg1=0x08900018,
                      arg2=6, arg3=2, version=4),
                event(2, "present", kind=29, arg0=0x04000000, arg1=3,
                      arg2=512, arg3=4, version=4),
            ],
            version=4,
        )
        bundle["recorder"]["enabled_classes"] = ["ge", "present"]
        return bundle

    def test_identical_ge_present_runs_match(self):
        baseline = self._display_bundle()
        candidate = copy.deepcopy(baseline)
        flight_diff.validate_bundle(baseline)
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH: 2 events aligned by sequence", result.stdout)

    def test_a_lost_graphics_device_is_a_present_event(self):
        """Kind 39 (#5857): valid in the present class, refused in another, and named in a report."""
        baseline = self._display_bundle()
        baseline["events"].append(event(3, "present", kind=39, arg0=1, arg1=0, version=4))
        baseline["recorder"]["recorded"] = 3
        baseline["terminal"]["sequence"] = 3
        flight_diff.validate_bundle(baseline)
        candidate = copy.deepcopy(baseline)
        candidate["events"][2]["arg1"] = 1
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, flight_diff.EXIT_DIVERGENCE, result.stdout + result.stderr)
        self.assertIn("graphics-lost (39)", result.stdout)
        baseline["events"][2]["class"] = "ge"
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(baseline)

    def test_first_ge_draw_count_divergence_names_event_and_field(self):
        baseline = self._display_bundle()
        candidate = copy.deepcopy(baseline)
        candidate["events"][0]["arg3"] = 3
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: sequence 1", result.stdout)
        self.assertIn("event index 0", result.stdout)
        self.assertIn("class=ge", result.stdout)
        self.assertIn("kind=ge-draw (25)", result.stdout)
        self.assertIn("arg3", result.stdout)

    def test_first_present_framebuffer_divergence_names_event_and_field(self):
        baseline = self._display_bundle()
        candidate = copy.deepcopy(baseline)
        candidate["events"][1]["arg0"] = 0x04044000
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: sequence 2", result.stdout)
        self.assertIn("event index 1", result.stdout)
        self.assertIn("class=present", result.stdout)
        self.assertIn("kind=present-frame (29)", result.stdout)
        self.assertIn("arg0", result.stdout)

    def test_different_ge_present_coverage_is_incomparable(self):
        baseline = self._display_bundle()
        candidate = copy.deepcopy(baseline)
        candidate["recorder"]["enabled_classes"] = ["present"]
        candidate["events"] = [candidate["events"][1]]
        candidate["events"][0]["sequence"] = 1
        candidate["recorder"]["recorded"] = 1
        candidate["terminal"]["sequence"] = 1
        with self.assertRaises(flight_diff.BundleIncomparable) as caught:
            flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertTrue(any("enabled event classes differ" in reason
                            for reason in caught.exception.reasons))

    def _run_cli(self, left, right):
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            left_path = temp_path / "left.json"
            right_path = temp_path / "right.json"
            left_path.write_text(json.dumps(left), encoding="utf-8")
            right_path.write_text(json.dumps(right), encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"),
                 str(left_path), str(right_path)],
                capture_output=True, text=True, check=False,
            )


class FlightBundleTests(unittest.TestCase):
    def test_equal_bundles_with_impossible_history_are_rejected(self):
        for case, record, terminal, classes, reason, fired in (
            ("noncontiguous ring", event(2, "sched", kind=3), 2, ["sched"], "exit", 0),
            ("unretained terminal", event(1, "sched", kind=3), 2, ["sched"], "exit", 0),
            ("disabled class", event(1, "sched", kind=3), 1, ["hle"], "exit", 0),
            ("fired exit", event(1, "sched", kind=3), 1, ["sched"], "exit", 1),
            ("unfired fatal", event(1, "fatal", kind=11), 1, ["fatal"], "fatal", 0),
        ):
            with self.subTest(case=case):
                bundle = make_bundle([record], terminal_reason=reason, terminal_sequence=terminal,
                                     terminal_kind=11 if reason == "fatal" else 0)
                bundle["recorder"]["enabled_classes"] = classes
                bundle["recorder"]["triggers"]["fired"] = fired
                with self.assertRaises(flight_diff.FlightDiffError) as caught:
                    flight_diff.diff_bundles(bundle, copy.deepcopy(bundle), "sequence")
                self.assertNotIsInstance(caught.exception, flight_diff.BundleIncomparable)

    def test_schema_accepts_source_safe_bundle(self):
        bundle = make_bundle(
            [
                event(1, "sched", arg0=0x10),
                event(2, "hle", arg0=0x1234),
                event(3, "prx", arg0=0x20),
                event(4, "fatal", arg0=0x30),
            ],
            terminal_reason="fatal",
            terminal_sequence=4,
        )
        bundle["recorder"]["triggers"]["fired"] = 1
        flight_diff.validate_bundle(bundle)

    def test_schema_v2_accepts_hle_return_value_and_diff_detects_changes(self):
        bundle = make_bundle([event(1, "hle", arg0=0x1234)])
        bundle["schema_version"] = 2
        bundle["events"][0]["schema_version"] = 2
        bundle["events"][0]["arguments"] = [1, 2, 3, 4]
        bundle["events"][0]["return_value"] = 0x80020001
        flight_diff.validate_bundle(bundle)

        candidate = copy.deepcopy(bundle)
        candidate["events"][0]["return_value"] = 0
        divergence = flight_diff.diff_bundles(bundle, candidate, "sequence")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "sequence 1")

    def test_schema_v2_requires_return_field_for_hle_import(self):
        bundle = make_bundle([event(1, "hle")])
        bundle["schema_version"] = 2
        bundle["events"][0]["schema_version"] = 2
        bundle["events"][0]["arguments"] = [0, 0, 0, 0]
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "return_value"):
            flight_diff.validate_bundle(bundle)

    def test_schema_v2_rejects_hle_event_with_mismatched_version(self):
        bundle = make_bundle([event(1, "hle")])
        bundle["schema_version"] = 2
        bundle["events"][0]["arguments"] = [0, 0, 0, 0]
        bundle["events"][0]["return_value"] = None
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "forbidden schema"):
            flight_diff.validate_bundle(bundle)

    def test_sanitizer_rejects_guest_derived_event_string(self):
        bundle = make_bundle([event(1, "hle")])
        bundle["events"][0]["guest_text"] = "private title payload"
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "not allowed"):
            flight_diff.validate_bundle(bundle)

    def test_sanitizer_rejects_path_string_even_in_allowed_shape(self):
        bundle = make_bundle([event(1, "hle")])
        bundle["build"]["compiled_date"] = "C:/private/trace.txt"
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_sanitizer_rejects_path_string_in_build_id(self):
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        bundle["build"]["build_id"] = "C:/private/trace.txt"
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_schema_v2_clock_stamp_bundle_is_still_readable(self):
        bundle = make_bundle([event(1, "sched", version=2)], version=2)
        flight_diff.validate_bundle(bundle)

    def test_schema_v3_records_reproducible_build_identity(self):
        bundle = make_bundle([event(1, "hle", arg0=0x1234, version=3)], version=3)
        bundle["events"][0]["arguments"] = [0, 0, 0, 0]
        bundle["events"][0]["return_value"] = None
        self.assertEqual(bundle["build"]["source_date_epoch"], 1758742400)
        self.assertEqual(
            bundle["build"]["build_id"],
            "0123456789abcdef0123456789abcdef01234567",
        )
        flight_diff.validate_bundle(bundle)

    def test_schema_pattern_matches_the_whole_string(self):
        # "$" in a search also matches before a trailing newline; a pattern must cover all of it.
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        bundle["build"]["build_id"] = "0123456789abcdef\n"
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "schema pattern"):
            flight_diff.validate_bundle(bundle)

    def test_schema_is_read_once_per_process(self):
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        candidate = make_bundle([event(1, "sched", arg0=1, version=3)], version=3)
        with mock.patch.object(flight_diff, "_SCHEMA_CACHE", None), \
             mock.patch.object(io, "open", wraps=io.open) as io_open, \
             mock.patch("builtins.open", wraps=open) as builtin_open:
            flight_diff.validate_bundle(bundle)
            self.assertIsNone(flight_diff.diff_bundles(bundle, copy.deepcopy(bundle), "sequence"))
            self.assertEqual(flight_diff.diff_bundles(bundle, candidate, "sequence"),
                             ("sequence 1", bundle["events"][0], candidate["events"][0]))
        schema_reads = [
            call for call in [*io_open.call_args_list, *builtin_open.call_args_list]
            if (call.args[0] if call.args else call.kwargs["file"]) in (
                flight_diff.SCHEMA_PATH, str(flight_diff.SCHEMA_PATH)
            )
        ]
        self.assertEqual(len(schema_reads), 1, "the flight schema must be read once")

    def test_schema_v3_rejects_compiled_clock_fields(self):
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        bundle["build"]["compiled_date"] = "Sep 24 2026"
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_schema_v1_rejects_reproducible_identity_fields(self):
        bundle = make_bundle([event(1, "sched")])
        bundle["build"]["source_date_epoch"] = 1758742400
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_schema_v3_requires_a_reproducible_identity(self):
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        bundle["build"]["source_date_epoch"] = None
        bundle["build"]["build_id"] = None
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "reproducible build identity"):
            flight_diff.validate_bundle(bundle)

    def test_schema_itself_rejects_an_identity_less_v3_build(self):
        schema = json.loads(flight_diff.SCHEMA_PATH.read_text(encoding="utf-8"))
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        bundle["build"]["source_date_epoch"] = None
        bundle["build"]["build_id"] = None
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff._validate_schema(bundle, schema)
        bundle["build"]["build_id"] = "0123456789abcdef"
        flight_diff._validate_schema(bundle, schema)

    def test_schema_v3_rejects_out_of_range_epoch(self):
        bundle = make_bundle([event(1, "sched", version=3)], version=3)
        bundle["build"]["source_date_epoch"] = -1
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_truncation_invariants_are_checked(self):
        bundle = make_bundle(
            [event(2, "sched"), event(3, "hle"), event(4, "prx")],
            recorded=4,
            dropped=2,
        )
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "retained plus dropped"):
            flight_diff.validate_bundle(bundle)

    def test_sequence_diff_reports_first_wrong_event(self):
        baseline = make_bundle([event(1, "sched"), event(2, "hle"), event(3, "prx")])
        candidate = copy.deepcopy(baseline)
        candidate["events"][1]["arg0"] = 0x99
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "sequence 2")
        self.assertEqual(divergence[1]["arg0"], 0)
        self.assertEqual(divergence[2]["arg0"], 0x99)

    def test_class_diff_pairs_repeated_events_by_class(self):
        baseline = make_bundle(
            [event(1, "sched", arg0=1), event(2, "sched", arg0=2), event(3, "hle", arg0=3)]
        )
        candidate = copy.deepcopy(baseline)
        candidate["events"][1]["arg0"] = 7
        divergence = flight_diff.diff_bundles(baseline, candidate, "class")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "class sched occurrence 1")

    def test_cli_returns_divergence_status(self):
        baseline = make_bundle([event(1, "sched")])
        candidate = copy.deepcopy(baseline)
        candidate["events"][0]["arg0"] = 4
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            left = temp_path / "left.json"
            right = temp_path / "right.json"
            left.write_text(json.dumps(baseline), encoding="utf-8")
            right.write_text(json.dumps(candidate), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"), str(left), str(right)],
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: sequence 1", result.stdout)


REFUSED_NID = 0x1579A159
SECOND_REFUSED_NID = 0x34B78343
THIRD_REFUSED_NID = 0x64D50C56
REFUSAL_RETURN = 0x80110001


def v5_refusals(nids, *, unlisted=0, first_pc=0x08900100, first_sequence=2):
    """A schema-5 refusals block built from per-NID counts (first refusal first)."""
    count = sum(entry["count"] for entry in nids) + unlisted
    return {
        "count": count,
        "first_nid": nids[0]["nid"] if count else None,
        "first_pc": first_pc if count else None,
        "first_sequence": first_sequence if count else 0,
        "nids": nids,
        "nids_unlisted": unlisted,
    }


def v5_bundle(events, *, reason, kind=0, arg0=0, sequence=None, fired=0, refusals):
    bundle = make_bundle(
        events, recorded=len(events), terminal_reason=reason, terminal_sequence=sequence,
        terminal_kind=kind, terminal_arg0=arg0, version=5,
        triggers={"first_fatal": True, "first_unsupported_nid": True, "fired": fired},
    )
    bundle["refusals"] = refusals
    return bundle


def v5_hle(sequence, nid=REFUSED_NID):
    return event(sequence, "hle", kind=1, arg0=nid, arg1=0, arg2=0, arg3=0, version=5,
                 arguments=[0, 0, 0, 0], return_value=REFUSAL_RETURN)


def v5_refused(sequence, nid=REFUSED_NID, pc=0x08900100):
    return event(sequence, "unsupported", kind=2, arg0=nid, arg1=REFUSAL_RETURN, arg2=0,
                 arg3=pc, version=5)


class RefusalTerminalSchemaTests(unittest.TestCase):
    """Schema 5: a named refusal is a counted event, and the terminal is what ended the run."""

    def test_inconsistent_refusal_metadata_rejects_equal_bundles(self):
        first = dict(v5_refused(1), arg2=0x110)
        second = dict(v5_refused(2), arg2=0x110)
        nid = {"nid": REFUSED_NID, "count": 1}
        cases = (
            ("first pc without a refusal", [], dict(v5_refusals([]), first_pc=0x08900100)),
            ("wrong first NID", [first], dict(v5_refusals([nid], first_sequence=1), first_nid=SECOND_REFUSED_NID)),
            ("duplicate NID entries", [first, second], v5_refusals([nid, dict(nid)], first_sequence=1)),
        )
        for case, events, refusals in cases:
            with self.subTest(case=case):
                bundle = v5_bundle(events, reason="exit", refusals=refusals)
                bundle["recorder"]["enabled_classes"] = ["unsupported"]
                with self.assertRaises(flight_diff.FlightDiffError) as caught:
                    flight_diff.diff_bundles(bundle, copy.deepcopy(bundle), "sequence")
                self.assertNotIsInstance(caught.exception, flight_diff.BundleIncomparable)

    def test_refusal_then_later_fatal_terminates_at_the_fatal(self):
        events = [
            v5_hle(1),
            v5_refused(2),
            event(3, "fatal", kind=12, arg0=0x08900100, arg1=0x0C, arg2=0, arg3=0, version=5),
        ]
        bundle = v5_bundle(events, reason="fatal", kind=12, arg0=0x0C, sequence=3, fired=1,
                           refusals=v5_refusals([{"nid": REFUSED_NID, "count": 1}]))
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["terminal"]["reason"], "fatal")
        self.assertEqual(bundle["refusals"]["first_nid"], REFUSED_NID)

    def test_refusal_then_clean_exit_terminates_at_the_exit(self):
        events = [v5_hle(1), v5_refused(2)]
        bundle = v5_bundle(events, reason="exit", arg0=7, sequence=2, fired=0,
                           refusals=v5_refusals([{"nid": REFUSED_NID, "count": 1}]))
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["terminal"]["reason"], "exit")

    def test_refusal_before_any_terminal_is_a_running_record(self):
        events = [v5_hle(1), v5_refused(2)]
        bundle = v5_bundle(events, reason="running", sequence=2, fired=0,
                           refusals=v5_refusals([{"nid": REFUSED_NID, "count": 1}]))
        flight_diff.validate_bundle(bundle)

    def test_budget_and_watchdog_hang_are_their_own_terminals(self):
        budget = v5_bundle([v5_hle(1)], reason="budget", arg0=41200, sequence=1, fired=0,
                           refusals=v5_refusals([]))
        flight_diff.validate_bundle(budget)
        hang_events = [
            v5_hle(1),
            event(2, "fatal", kind=17, arg0=0, arg1=600, arg2=600, arg3=0, version=5),
        ]
        hang = v5_bundle(hang_events, reason="hang", kind=17, arg0=600, sequence=2, fired=1,
                         refusals=v5_refusals([]))
        flight_diff.validate_bundle(hang)

    def test_budget_stop_cannot_be_a_fired_trigger(self):
        bundle = v5_bundle([v5_hle(1)], reason="budget", arg0=41200, sequence=1, fired=1,
                           refusals=v5_refusals([]))
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "without a fired trigger"):
            flight_diff.validate_bundle(bundle)

    def test_watchdog_hang_must_be_a_fired_trigger(self):
        bundle = v5_bundle([v5_hle(1)], reason="hang", kind=17, arg0=600, sequence=1, fired=0,
                           refusals=v5_refusals([]))
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "is a fired trigger"):
            flight_diff.validate_bundle(bundle)

    def test_refusal_counts_must_account_for_every_refusal(self):
        bogus = v5_refusals([{"nid": REFUSED_NID, "count": 1}])
        bogus["count"] = 2
        bundle = v5_bundle([v5_hle(1), v5_refused(2)], reason="exit", arg0=0, sequence=2,
                           fired=0, refusals=bogus)
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "must account for every refusal"):
            flight_diff.validate_bundle(bundle)

    def test_unlisted_refusals_are_accounted_for(self):
        refusals = v5_refusals([{"nid": REFUSED_NID, "count": 1}], unlisted=2)
        bundle = v5_bundle([v5_hle(1), v5_refused(2)], reason="exit", arg0=0, sequence=2,
                           fired=0, refusals=refusals)
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["refusals"]["count"], 3)

    def test_refusal_with_no_first_nid_is_malformed(self):
        refusals = v5_refusals([])
        refusals["count"] = 1
        bundle = v5_bundle([v5_hle(1)], reason="exit", arg0=0, sequence=1, fired=0,
                           refusals=refusals)
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "first refused NID"):
            flight_diff.validate_bundle(bundle)

    def test_schema_4_frozen_refusal_bundle_still_reads(self):
        # Pre-fix bundles froze at their first refusal; they keep validating, and carry no
        # refusals block of their own.
        events = [
            event(1, "hle", kind=1, arg0=REFUSED_NID, arg1=0, arg2=0, arg3=0, version=4,
                  arguments=[0, 0, 0, 0], return_value=REFUSAL_RETURN),
            event(2, "unsupported", kind=2, arg0=REFUSED_NID, arg1=REFUSAL_RETURN, arg2=0,
                  arg3=0x08900100, version=4),
        ]
        bundle = make_bundle(events, terminal_reason="unsupported-nid", terminal_kind=2,
                             terminal_arg0=REFUSED_NID, version=4)
        flight_diff.validate_bundle(bundle)
        self.assertNotIn("refusals", bundle)

    def test_schema_4_rejects_schema_5_terminals_and_blocks(self):
        bundle = make_bundle([event(1, "hle", kind=1, arg0=1, arg1=0, arg2=0, arg3=0, version=4,
                                    arguments=[0, 0, 0, 0], return_value=0)],
                             terminal_reason="exit", version=4)
        bundle["terminal"]["reason"] = "budget"
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "terminal.reason"):
            flight_diff.validate_bundle(bundle)


class RuntimeAbiPinTests(unittest.TestCase):
    """The schema's ``cpu_state_abi`` pin follows the one header definition the recorder stamps.

    #812 moved CpuState to v3 while the recorder kept writing the literal 2 and the schema kept
    pinning 2, so flight_diff compared v2 and v3 bundles as the same runtime. The number has
    one source (src/rt/recomp.h); this test fails the moment the schema or a recorder literal
    drifts from it.
    """

    def test_schema_pins_the_header_version_and_the_recorder_stamps_the_macro(self):
        header = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        match = re.search(r"^#define SR_CPUSTATE_ABI_VERSION (\d+)u$", header, re.MULTILINE)
        self.assertIsNotNone(match, "recomp.h must define SR_CPUSTATE_ABI_VERSION <n>u")
        schema = json.loads(flight_diff.SCHEMA_PATH.read_text(encoding="utf-8"))
        pinned = schema["properties"]["runtime"]["properties"]["cpu_state_abi"]["const"]
        self.assertEqual(pinned, int(match.group(1)))
        recorder = (ROOT / "src" / "rt" / "flight_recorder.c").read_text(encoding="utf-8")
        self.assertIn('#include "recomp.h"', recorder)
        # The one and only mention of the field in the recorder is the %u stamp of the macro.
        self.assertIn('\\"cpu_state_abi\\": %u},\\n",', recorder)
        self.assertIn("(unsigned)SR_CPUSTATE_ABI_VERSION) >= 0;", recorder)
        self.assertEqual(recorder.count("cpu_state_abi"), 1, "a second cpu_state_abi token would be a literal")


class RefusalComparisonTests(unittest.TestCase):
    """Schema 5: the refusals block is compared after the terminal, field by field."""

    FIELDS = ("count", "first_nid", "first_pc", "first_sequence", "nids")

    def _pair(self):
        events = [v5_hle(1), v5_refused(2), v5_hle(3, SECOND_REFUSED_NID),
                  v5_refused(4, SECOND_REFUSED_NID, pc=0x08900200)]
        refusals = v5_refusals([{"nid": REFUSED_NID, "count": 1},
                                {"nid": SECOND_REFUSED_NID, "count": 1}])
        baseline = v5_bundle(events, reason="exit", arg0=0, sequence=4, fired=0,
                             refusals=refusals)
        return baseline, copy.deepcopy(baseline)

    def _candidate_differing_in(self, field):
        """A candidate whose events and terminal match the baseline; only the block moves."""
        baseline, candidate = self._pair()
        refusals = candidate["refusals"]
        if field == "count":
            refusals["nids_unlisted"] = 1
            refusals["count"] = 3
        elif field == "first_nid":
            refusals["first_nid"] = SECOND_REFUSED_NID
            refusals["nids"].reverse()
        elif field == "first_pc":
            refusals["first_pc"] = 0x08900300
        elif field == "first_sequence":
            refusals["first_sequence"] = 3
        else:
            refusals["nids"][1] = {"nid": THIRD_REFUSED_NID, "count": 1}
        flight_diff.validate_bundle(baseline)
        flight_diff.validate_bundle(candidate)
        return baseline, candidate

    def test_identical_refusals_match_under_schema_5(self):
        baseline, candidate = self._pair()
        for align in ("sequence", "class"):
            with self.subTest(align=align):
                self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, align))
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH:", result.stdout)

    def test_refusals_only_difference_diverges_under_schema_5(self):
        for field in self.FIELDS:
            for align in ("sequence", "class"):
                with self.subTest(field=field, align=align):
                    baseline, candidate = self._candidate_differing_in(field)
                    self.assertEqual(baseline["events"], candidate["events"])
                    divergence = flight_diff.diff_bundles(baseline, candidate, align)
                    self.assertIsNotNone(divergence)
                    self.assertEqual(divergence[0], f"refusals.{field}")
                    self.assertEqual(divergence[1], baseline["refusals"])
                    self.assertEqual(divergence[2], candidate["refusals"])

    def test_cli_names_the_refusals_field_that_differs(self):
        for field in self.FIELDS:
            with self.subTest(field=field):
                baseline, candidate = self._candidate_differing_in(field)
                result = self._run_cli(baseline, candidate)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(f"DIVERGENCE: refusals.{field}", result.stdout)
                self.assertNotIn("event index", result.stdout)
                self.assertIn(
                    json.dumps(candidate["refusals"], sort_keys=True, separators=(",", ":")),
                    result.stdout,
                )
                self.assertEqual(result.stderr, "")

    def test_terminal_difference_is_reported_before_refusals(self):
        baseline, candidate = self._candidate_differing_in("first_pc")
        candidate["terminal"]["arg0"] = 9
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertEqual(divergence[0], "terminal arg0")

    def test_schema_4_bundles_without_a_block_compare_through_their_events(self):
        events = [
            event(1, "hle", kind=1, arg0=REFUSED_NID, arg1=0, arg2=0, arg3=0, version=4,
                  arguments=[0, 0, 0, 0], return_value=REFUSAL_RETURN),
            event(2, "unsupported", kind=2, arg0=REFUSED_NID, arg1=REFUSAL_RETURN, arg2=0,
                  arg3=0x08900100, version=4),
        ]
        baseline = make_bundle(events, terminal_reason="unsupported-nid", terminal_kind=2,
                               terminal_arg0=REFUSED_NID, version=4)
        self.assertIsNone(
            flight_diff.diff_bundles(baseline, copy.deepcopy(baseline), "sequence"))
        candidate = copy.deepcopy(baseline)
        candidate["events"][1]["arg3"] = 0x08900200
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertEqual(divergence[0], "sequence 2")

    def _run_cli(self, left, right) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            left_path = temp_path / "left.json"
            right_path = temp_path / "right.json"
            left_path.write_text(json.dumps(left), encoding="utf-8")
            right_path.write_text(json.dumps(right), encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"),
                 str(left_path), str(right_path)],
                capture_output=True, text=True, check=False,
            )


def v5_nan_origin(sequence, *, pc=0x08900010, domain=2, result=1, register=5, lane=2, vbl=1180):
    """A schema 5 SR_NAN_TRAP origin: arg1 packs domain, result class and destination."""
    packed = domain | (result << 8) | (register << 16)
    return event(sequence, "fault", kind=30, arg0=pc, arg1=packed, arg2=lane, arg3=vbl,
                 version=5)


class NanOriginFlightTests(unittest.TestCase):
    """Issue #320: an SR_NAN_TRAP origin is a fault-class event, and the first one localises.

    The origin is recorded where the trap reports it, before any later value it corrupts, so
    a first-divergence comparison names the origin rather than the draw that showed it.
    """

    def _clean_run(self):
        events = [
            v5_hle(1),
            event(2, "ge", kind=25, arg0=0x08900000, arg1=0x08900018, arg2=6, arg3=6, version=5),
            event(3, "ge", kind=25, arg0=0x08900000, arg1=0x08900018, arg2=6, arg3=6, version=5),
        ]
        return v5_bundle(events, reason="exit", arg0=0, sequence=3, fired=0,
                         refusals=v5_refusals([]))

    def _origin_run(self):
        """The origin at sequence 2 and the draw it corrupts at sequence 3."""
        events = [
            v5_hle(1),
            v5_nan_origin(2),
            event(3, "ge", kind=25, arg0=0x08900000, arg1=0x08900018, arg2=6, arg3=2, version=5),
        ]
        return v5_bundle(events, reason="exit", arg0=0, sequence=3, fired=0,
                         refusals=v5_refusals([]))

    def test_nan_origin_is_schema_valid_and_decodes_its_operands(self):
        vfpu = v5_nan_origin(2)
        flight_diff.validate_bundle(v5_bundle([v5_hle(1), vfpu], reason="exit", arg0=0,
                                              sequence=2, fired=0, refusals=v5_refusals([])))
        identity = flight_diff._event_identity(vfpu)
        self.assertIn("class=fault kind=nan-origin (30) sequence=2", identity)
        self.assertIn("pc=0x08900010 domain=vfpu dst=v5 result=nan lane=2 vbl=1180", identity)
        scalar = v5_nan_origin(2, pc=0x08900020, domain=1, result=3, register=3, lane=0)
        self.assertIn("pc=0x08900020 domain=fpu dst=f3 result=-inf lane=0 vbl=1180",
                      flight_diff._event_identity(scalar))

    def test_first_nan_origin_is_localised_before_its_symptom(self):
        baseline = self._clean_run()
        candidate = self._origin_run()
        flight_diff.validate_bundle(candidate)
        divergence = flight_diff.diff_bundles(baseline, candidate, "sequence")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "sequence 2")
        self.assertEqual(divergence[2]["kind"], 30)
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: sequence 2", result.stdout)
        self.assertIn("candidate event: event index 1 class=fault kind=nan-origin (30) "
                      "sequence=2 pc=0x08900010 domain=vfpu dst=v5 result=nan lane=2 vbl=1180",
                      result.stdout)

    def test_class_alignment_names_the_first_nan_origin_occurrence(self):
        baseline, candidate = self._clean_run(), self._origin_run()
        divergence = flight_diff.diff_bundles(baseline, candidate, "class")
        self.assertIsNotNone(divergence)
        self.assertEqual(divergence[0], "class fault occurrence 0")
        self.assertEqual(divergence[2]["kind"], 30)
        result = self._run_cli_aligned(baseline, candidate, "class")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: class fault occurrence 0", result.stdout)
        self.assertIn("pc=0x08900010 domain=vfpu dst=v5 result=nan lane=2 vbl=1180", result.stdout)

    def test_nan_origin_outside_the_fault_class_is_malformed(self):
        bundle = self._origin_run()
        bundle["events"][1]["class"] = "ge"
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)
        # The schema rule runs first in validate_bundle; the validator's own rule is checked too.
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "belongs to the fault class"):
            flight_diff._validate_nan_origin_events(bundle["events"])

    def test_nan_origin_operands_are_range_checked(self):
        cases = {
            "unknown domain": dict(domain=3),
            "unknown result class": dict(result=0),
            "fpu register past f31": dict(domain=1, register=32, lane=0),
            "fpu lane past its single result": dict(domain=1, register=3, lane=1),
            "vfpu lane past the sixteen lanes of a matrix": dict(lane=16),
            "vfpu register past v127": dict(register=128),
        }
        for label, fields in cases.items():
            with self.subTest(case=label):
                bundle = v5_bundle([v5_hle(1), v5_nan_origin(2, **fields)], reason="exit",
                                   arg0=0, sequence=2, fired=0, refusals=v5_refusals([]))
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_nan_origin_packing_leaves_no_stray_bits(self):
        bundle = v5_bundle([v5_hle(1), v5_nan_origin(2)], reason="exit", arg0=0, sequence=2,
                           fired=0, refusals=v5_refusals([]))
        bundle["events"][1]["arg1"] |= 1 << 24
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "above its packed"):
            flight_diff.validate_bundle(bundle)

    def _run_cli(self, left, right):
        return self._run_cli_aligned(left, right, "sequence")

    def _run_cli_aligned(self, left, right, align):
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            left_path = temp_path / "left.json"
            right_path = temp_path / "right.json"
            left_path.write_text(json.dumps(left), encoding="utf-8")
            right_path.write_text(json.dumps(right), encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"),
                 str(left_path), str(right_path), "--align", align],
                capture_output=True, text=True, check=False,
            )


WAIT_SEMA_NID = 0x4E3A1105
ALLOCATE_VPL_NID = 0xBED27435


def v6_thread(uid, *, state="wait-object", why="object", priority=32, wait_type=3,
              wait_object=0, block_nid=None, pc=0x08900100, ra=0x08900200, waited_us=None,
              deadline_us=None, suspended=False):
    return {
        "uid": uid, "priority": priority, "state": state, "suspended": suspended, "why": why,
        "wait_type": wait_type, "wait_object": wait_object, "block_nid": block_nid,
        "pc": pc, "ra": ra, "waited_us": waited_us, "deadline_us": deadline_us,
    }


def v6_threads():
    """A blocked main thread, a delayed worker, and a ready thread that waits on nothing."""
    return [
        v6_thread(0x110, why="object", wait_object=0x1234, block_nid=ALLOCATE_VPL_NID,
                  waited_us=180_000_000),
        v6_thread(0x111, state="wait-delay", why="delay", wait_type=2, block_nid=0xCEADEB47,
                  waited_us=500, deadline_us=1500),
        v6_thread(0x112, state="ready", why="none", wait_type=0),
    ]


def v6_bundle(events, *, threads, reason="exit", sequence=None, fired=0, dropped=0):
    for record in events:
        record["schema_version"] = 6
    bundle = make_bundle(
        events, recorded=len(events) + dropped, dropped=dropped, terminal_reason=reason,
        terminal_sequence=sequence, version=6,
        triggers={"first_fatal": True, "first_unsupported_nid": True, "fired": fired},
    )
    bundle["refusals"] = v5_refusals([])
    bundle["threads"] = threads
    return bundle


class ThreadSnapshotTests(unittest.TestCase):
    """Schema 6 (#320): every bundle carries a terminal snapshot of the guest threads."""

    def _events(self):
        return [event(1, "sched", kind=4, arg0=0x110, arg1=0x110, arg2=0x1234, version=6)]

    def test_schema_6_bundle_with_threads_validates(self):
        bundle = v6_bundle(self._events(), threads=v6_threads(), sequence=1)
        flight_diff.validate_bundle(bundle)

    def test_schema_6_bundle_with_no_scheduler_has_an_empty_block(self):
        flight_diff.validate_bundle(v6_bundle(self._events(), threads=[], sequence=1))

    def test_schema_6_requires_the_threads_block(self):
        bundle = v6_bundle(self._events(), threads=[], sequence=1)
        del bundle["threads"]
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "missing required property 'threads'"):
            flight_diff.validate_bundle(bundle)

    def test_schema_5_bundle_still_validates_and_carries_no_threads(self):
        bundle = v5_bundle([v5_hle(1)], reason="exit", sequence=1, fired=0,
                           refusals=v5_refusals([]))
        flight_diff.validate_bundle(bundle)
        bundle["threads"] = []
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "forbidden schema"):
            flight_diff.validate_bundle(bundle)

    def test_thread_entries_are_scalar_and_self_consistent(self):
        cases = {
            "a ready thread names no wait": v6_thread(0x112, state="ready", why="object"),
            "a delay is a delay": v6_thread(0x111, state="wait-delay", why="object", wait_type=2),
            "a ready thread has not waited": v6_thread(0x112, state="ready", why="none",
                                                       wait_type=0, waited_us=5),
            "an unknown state": v6_thread(0x112, state="blocked"),
            "a negative wait": v6_thread(0x110, waited_us=-1),
            "a NID out of range": v6_thread(0x110, block_nid=1 << 32),
        }
        for label, thread in cases.items():
            with self.subTest(label):
                bundle = v6_bundle(self._events(), threads=[thread], sequence=1)
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)
        bundle = v6_bundle(self._events(), threads=[v6_thread(0x110)], sequence=1)
        bundle["threads"][0]["name"] = "main"
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "not allowed"):
            flight_diff.validate_bundle(bundle)

    def test_each_thread_is_listed_once_and_one_runs_at_most(self):
        duplicate = v6_bundle(self._events(), threads=[v6_thread(0x110), v6_thread(0x110)],
                              sequence=1)
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "listed once"):
            flight_diff.validate_bundle(duplicate)
        running = v6_thread(0x110, state="running", why="none", wait_type=0)
        two = v6_bundle(self._events(), threads=[running, dict(running, uid=0x111)], sequence=1)
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "at most one thread is running"):
            flight_diff.validate_bundle(two)

    def test_threads_are_reported_not_compared(self):
        baseline = v6_bundle(self._events(), threads=v6_threads(), sequence=1)
        candidate = v6_bundle(self._events(), threads=[], sequence=1)
        self.assertIsNone(flight_diff.diff_bundles(baseline, candidate, "sequence"))

    def test_cli_prints_each_sides_waiting_threads(self):
        baseline = v6_bundle(self._events(), threads=[], sequence=1)
        candidate = v6_bundle(self._events(), threads=v6_threads(), sequence=1)
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, flight_diff.EXIT_MATCH, result.stderr)
        lines = result.stdout.splitlines()
        start = lines.index("waiting threads (candidate): 2")
        self.assertEqual(lines[start + 1:start + 4], [
            "  uid=0x110 why=object wait_object=0x1234 block_nid=0xbed27435 waited_us=180000000",
            "  uid=0x111 why=delay wait_object=0x0 block_nid=0xceadeb47 waited_us=500",
            "waiting threads (baseline): none",
        ])

    def test_cli_names_the_wait_even_when_the_window_slid(self):
        # A stalled run keeps generating events, so its window slides and the pair is
        # incomparable; what the stalled thread waits on is still printed.
        events = [event(sequence, "sched", kind=3, arg0=0x111, arg1=0x111, version=6)
                  for sequence in range(3, 7)]
        candidate = v6_bundle(events, threads=v6_threads(), sequence=6, dropped=2)
        baseline = v6_bundle(self._events(), threads=[], sequence=1)
        result = self._run_cli(baseline, candidate)
        self.assertEqual(result.returncode, flight_diff.EXIT_INCOMPARABLE, result.stderr)
        self.assertIn("candidate dropped 2 events", result.stdout)
        self.assertIn("waiting threads (candidate): 2\n"
                      "  uid=0x110 why=object wait_object=0x1234 block_nid=0xbed27435 "
                      "waited_us=180000000\n", result.stdout)
        self.assertIn("waiting threads (baseline): none", result.stdout)

    def test_cli_output_for_schema_5_bundles_is_unchanged(self):
        bundle = v5_bundle([v5_hle(1)], reason="exit", sequence=1, fired=0,
                           refusals=v5_refusals([]))
        result = self._run_cli(bundle, copy.deepcopy(bundle))
        self.assertEqual(result.returncode, flight_diff.EXIT_MATCH, result.stderr)
        self.assertNotIn("waiting threads", result.stdout)

    def test_schema_pins_the_recorder_version_and_thread_cap(self):
        header = (ROOT / "src" / "rt" / "flight_recorder.h").read_text(encoding="utf-8")
        # A bundle with the service class on has a version of its own (#5330).
        version = int(re.search(r"SR_FLIGHT_SCHEMA_VERSION_SERVICE = (\d+)u", header).group(1))
        self.assertEqual(int(re.search(r"SR_FLIGHT_SCHEMA_VERSION = (\d+)u", header).group(1)), version - 1)
        cap = int(re.search(r"SR_FLIGHT_MAX_THREADS = (\d+)u", header).group(1))
        schema = json.loads(flight_diff.SCHEMA_PATH.read_text(encoding="utf-8"))
        self.assertEqual(max(schema["properties"]["schema_version"]["enum"]), version)
        self.assertEqual(schema["properties"]["threads"]["maxItems"], cap)

    def _run_cli(self, left, right) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as temp:
            temp_path = Path(temp)
            left_path = temp_path / "left.json"
            right_path = temp_path / "right.json"
            left_path.write_text(json.dumps(left), encoding="utf-8")
            right_path.write_text(json.dumps(right), encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"),
                 str(left_path), str(right_path)],
                capture_output=True, text=True, check=False,
            )


def v7_triggers(mode="none", *, pc=None, ge_draw=None, checkpoint=None, fired=0):
    return {"first_fatal": True, "first_unsupported_nid": True, "mode": mode, "pc": pc,
            "ge_draw": ge_draw, "checkpoint": checkpoint, "fired": fired}


def v7_bundle(events, *, triggers=None, reason="exit", sequence=None, kind=0, arg0=0,
              classes=None, watch_range=None, limit=8, dropped=0):
    for record in events:
        record["schema_version"] = 7
    bundle = make_bundle(
        events, recorded=len(events) + dropped, dropped=dropped, terminal_reason=reason,
        terminal_sequence=sequence, terminal_kind=kind, terminal_arg0=arg0, version=7,
        triggers=triggers if triggers is not None else v7_triggers(),
    )
    if classes is not None:
        bundle["recorder"]["enabled_classes"] = classes
    bundle["recorder"]["limit"] = limit
    bundle["recorder"]["watch_range"] = watch_range
    bundle["refusals"] = v5_refusals([])
    bundle["threads"] = []
    return bundle


PC_TRIGGER = 0x08804010


def v7_hle(sequence, pc, value=0):
    return event(sequence, "hle", kind=1, arg0=0x12345678, arg2=pc, arg3=pc + 8, version=7,
                 arguments=[value, 2, 3, 4], return_value=0)


class TriggerPolicySchemaTests(unittest.TestCase):
    """Schema 7 (#320, folded from #1433): trigger modes and the watch class."""

    def _pc_triggered(self, *, value=0):
        events = [event(1, "sched", kind=3, version=7), v7_hle(2, PC_TRIGGER - 8, value),
                  v7_hle(3, PC_TRIGGER)]
        return v7_bundle(events, triggers=v7_triggers("pc", pc=PC_TRIGGER, fired=1),
                         reason="trigger", sequence=3, kind=1, arg0=PC_TRIGGER)

    def _checkpoint_triggered(self):
        events = [event(1, "sched", kind=3, arg1=0x110),
                  event(2, "sched", kind=4, arg0=0x110, arg1=0x110),
                  event(3, "sched", kind=3, arg0=0x110, arg1=0x111),
                  event(4, "sched", kind=4, arg0=0x111, arg1=0x111),
                  event(5, "sched", kind=3, arg0=0x111, arg1=0x112)]
        checkpoint = {"kind": 3, "occurrence": 2, "after": 2}
        return v7_bundle(events, triggers=v7_triggers("checkpoint", checkpoint=checkpoint, fired=1),
                         reason="trigger", sequence=3, kind=3, arg0=2, classes=["sched"])

    def test_untriggered_schema_7_bundle_validates(self):
        flight_diff.validate_bundle(v7_bundle([event(1, "sched", kind=3, version=7)]))

    def test_pc_triggered_bundle_validates(self):
        flight_diff.validate_bundle(self._pc_triggered())

    def test_schema_7_requires_the_trigger_policy(self):
        bundle = v7_bundle([event(1, "sched", kind=3, version=7)])
        del bundle["recorder"]["triggers"]["mode"]
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "missing required property 'mode'"):
            flight_diff.validate_bundle(bundle)

    def test_schema_6_cannot_carry_schema_7_fields(self):
        base = v6_bundle([event(1, "sched", kind=3, version=6)], threads=[], sequence=1)
        cases = {
            "watch class": lambda b: b["recorder"]["enabled_classes"].append("watch"),
            "trigger mode": lambda b: b["recorder"]["triggers"].update(mode="none"),
            "watch range": lambda b: b["recorder"].update(watch_range=None),
            "trigger terminal": lambda b: b["terminal"].update(reason="trigger"),
        }
        for name, mutate in cases.items():
            with self.subTest(name=name):
                bundle = copy.deepcopy(base)
                mutate(bundle)
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_trigger_terminal_needs_an_armed_mode(self):
        bundle = self._pc_triggered()
        bundle["recorder"]["triggers"] = v7_triggers(fired=1)
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "needs an armed trigger mode"):
            flight_diff.validate_bundle(bundle)

    def test_parameters_are_set_exactly_for_their_mode(self):
        bundle = v7_bundle([event(1, "sched", kind=3, version=7)],
                           triggers=v7_triggers("none", pc=PC_TRIGGER))
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "pc is set exactly when"):
            flight_diff.validate_bundle(bundle)

    def test_pc_trigger_must_name_the_first_event_at_its_pc(self):
        wrong_pc = self._pc_triggered()
        wrong_pc["recorder"]["triggers"]["pc"] = PC_TRIGGER - 8
        wrong_pc["terminal"]["arg0"] = PC_TRIGGER - 8
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "names an event at the armed pc"):
            flight_diff.validate_bundle(wrong_pc)
        late = self._pc_triggered()
        late["events"][1]["arg2"] = PC_TRIGGER
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "first event at the armed pc"):
            flight_diff.validate_bundle(late)

    def test_pc_trigger_terminal_must_agree_with_the_matched_event(self):
        for field, wrong in (("kind", 3), ("arg0", PC_TRIGGER + 4)):
            with self.subTest(field=field):
                bundle = self._pc_triggered()
                bundle["terminal"][field] = wrong
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_pc_trigger_rejects_the_wrong_pc_in_the_matched_event(self):
        bundle = self._pc_triggered()
        flight_diff.validate_bundle(bundle)
        bundle["events"][-1]["arg2"] = PC_TRIGGER + 4
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_every_recorder_kind_has_its_name_and_class_here(self):
        """The C enum, the names this tool prints and the class table agree, the last kind included."""
        header = (ROOT / "src" / "rt" / "flight_recorder.h").read_text(encoding="utf-8")
        kinds = {int(value): name.lower().replace("_", "-") for name, value in
                 re.findall(r"^\s*SR_FLIGHT_KIND_(\w+) = (\d+)u", header, re.M)}
        self.assertEqual(kinds, flight_diff.EVENT_KIND_NAMES)
        last = re.search(r"SR_FLIGHT_KIND_LAST = SR_FLIGHT_KIND_(\w+)", header)
        assert last is not None
        self.assertEqual(kinds[max(kinds)], last.group(1).lower().replace("_", "-"))
        self.assertEqual([kind for kind in kinds if flight_diff._kind_class(kind) is None], [])
        schema = json.loads(flight_diff.SCHEMA_PATH.read_text(encoding="utf-8"))
        checkpoint = schema["properties"]["recorder"]["properties"]["triggers"]["properties"]["checkpoint"]
        self.assertEqual(checkpoint["properties"]["kind"]["maximum"], max(kinds))

    def test_trigger_policy_rejects_kinds_it_cannot_record(self):
        for case, triggers, classes in (
            ("watch class disabled", v7_triggers("watch"), ["sched"]),
            ("GE class disabled", v7_triggers("ge-draw", ge_draw=1), ["sched"]),
            ("fatal checkpoint", v7_triggers("checkpoint", checkpoint={"kind": 11, "occurrence": 1, "after": 0}),
             ["fatal"]),
            ("checkpoint class disabled", v7_triggers("checkpoint", checkpoint={"kind": 3, "occurrence": 1, "after": 0}),
             ["hle"]),
            ("a service kind without the service class", v7_triggers("checkpoint", checkpoint={"kind": 33, "occurrence": 1, "after": 0}),
             ["present"]),
        ):
            with self.subTest(case=case):
                bundle = v7_bundle([], triggers=triggers, classes=classes)
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_record_freezes_at_a_non_checkpoint_trigger(self):
        bundle = self._pc_triggered()
        bundle["terminal"]["sequence"] = 2
        bundle["recorder"]["triggers"]["pc"] = PC_TRIGGER - 8
        bundle["terminal"]["arg0"] = PC_TRIGGER - 8
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "freezes at the trigger"):
            flight_diff.validate_bundle(bundle)

    def test_checkpoint_window_is_bounded_by_after_and_the_limit(self):
        bundle = self._checkpoint_triggered()
        flight_diff.validate_bundle(bundle)
        too_long = copy.deepcopy(bundle)
        too_long["recorder"]["triggers"]["checkpoint"]["after"] = 1
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "end of its window"):
            flight_diff.validate_bundle(too_long)
        past_limit = copy.deepcopy(bundle)
        past_limit["recorder"]["triggers"]["checkpoint"]["after"] = 8
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "shorter than the limit"):
            flight_diff.validate_bundle(past_limit)
        wrong_occurrence = copy.deepcopy(bundle)
        wrong_occurrence["recorder"]["triggers"]["checkpoint"]["occurrence"] = 1
        wrong_occurrence["terminal"]["arg0"] = 1
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "fires at the armed occurrence"):
            flight_diff.validate_bundle(wrong_occurrence)

    def test_a_shorter_checkpoint_window_is_a_divergence_not_a_match(self):
        # A run that ends inside the post-trigger window keeps the trigger terminal, so the
        # terminals agree; the event missing from the shorter window is the divergence.
        longer = self._checkpoint_triggered()
        shorter = copy.deepcopy(longer)
        extra = shorter["events"].pop()
        shorter["recorder"]["recorded"] = len(shorter["events"])
        for align, label in (("sequence", "sequence 5"), ("class", "class sched occurrence 4")):
            with self.subTest(align=align, extra_on="baseline"):
                self.assertEqual(flight_diff.diff_bundles(longer, shorter, align), (label, extra, None))
            with self.subTest(align=align, extra_on="candidate"):
                self.assertEqual(flight_diff.diff_bundles(shorter, longer, align), (label, None, extra))
        with tempfile.TemporaryDirectory() as directory:
            left = Path(directory) / "baseline.json"
            right = Path(directory) / "candidate.json"
            left.write_text(json.dumps(longer), encoding="utf-8")
            right.write_text(json.dumps(shorter), encoding="utf-8")
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                status = flight_diff.main([str(left), str(right)])
            self.assertEqual(status, flight_diff.EXIT_DIVERGENCE)
            self.assertIn("DIVERGENCE: sequence 5", output.getvalue())
            self.assertIn("candidate event: <absent>", output.getvalue())

    def test_ge_draw_trigger_fires_at_its_ordinal(self):
        events = [event(1, "ge", kind=20, version=7), event(2, "ge", kind=25, arg3=3, version=7),
                  event(3, "ge", kind=25, arg3=4, version=7)]
        bundle = v7_bundle(events, triggers=v7_triggers("ge-draw", ge_draw=2, fired=1),
                           reason="trigger", sequence=3, kind=25, arg0=2, classes=["ge"])
        flight_diff.validate_bundle(bundle)
        bundle["recorder"]["triggers"]["ge_draw"] = 3
        bundle["terminal"]["arg0"] = 3
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "armed draw ordinal"):
            flight_diff.validate_bundle(bundle)

    def test_watch_changes_stay_inside_the_recorded_range(self):
        watch_range = {"address": 0x08A00000, "length": 8}
        change = event(1, "watch", kind=31, arg0=0x08800100, arg1=0x08A00006, arg2=4,
                       arg3=0xAABBCCDD, version=7)
        bundle = v7_bundle([change], classes=["watch"], watch_range=watch_range)
        flight_diff.validate_bundle(bundle)
        outside = copy.deepcopy(bundle)
        outside["events"][0]["arg1"] = 0x08A00008
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "does not touch the recorded watch range"):
            flight_diff.validate_bundle(outside)
        stray = copy.deepcopy(bundle)
        stray["events"][0]["arg2"] = 4 | (1 << 9)
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "width and the known bit only"):
            flight_diff.validate_bundle(stray)
        no_class = copy.deepcopy(bundle)
        no_class["recorder"]["enabled_classes"] = ["hle"]
        no_class["events"] = []
        no_class["recorder"]["recorded"] = 0
        no_class["terminal"]["sequence"] = 0
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "exactly when the watch class is on"):
            flight_diff.validate_bundle(no_class)

    def test_watch_changes_require_nonempty_overlap(self):
        address = 0x08A00000
        for store, width in ((address + 1, 0), (address - 4, 4)):
            with self.subTest(store=store, width=width):
                change = event(1, "watch", kind=31, arg0=0x08800100, arg1=store, arg2=width, arg3=1)
                bundle = v7_bundle([change], classes=["watch"],
                                   watch_range={"address": address, "length": 8})
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_watch_trigger_names_the_first_change_and_its_store_address(self):
        address = 0x08A00000
        first = event(1, "watch", kind=31, arg0=0x08800100, arg1=address, arg2=4, arg3=1)
        # The first write populated the shadow. The second changes a known byte.
        second = event(2, "watch", kind=31, arg0=0x08800104, arg1=address, arg2=4 | (1 << 8), arg3=2)
        for case, events, terminal_address in (
            ("wrong store address", [first], address + 4),
            ("late trigger", [first, second], address),
        ):
            with self.subTest(case=case):
                bundle = v7_bundle(events, triggers=v7_triggers("watch", fired=1),
                                   reason="trigger", kind=31, arg0=terminal_address,
                                   classes=["watch"], watch_range={"address": address, "length": 8})
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_checkpoint_terminal_names_the_armed_occurrence(self):
        checkpoint = {"kind": 3, "occurrence": 1, "after": 0}
        bundle = v7_bundle([event(1, "sched", kind=3, arg1=0x110)],
                           triggers=v7_triggers("checkpoint", checkpoint=checkpoint, fired=1),
                           reason="trigger", kind=3, arg0=2, classes=["sched"])
        with self.assertRaises(flight_diff.FlightDiffError):
            flight_diff.validate_bundle(bundle)

    def test_slid_trigger_windows_cannot_retain_more_than_the_armed_ordinal(self):
        for events, triggers in (
            ([event(2, "ge", kind=25, arg0=0x08900000, arg1=0x08900004, arg2=3, arg3=3),
              event(3, "ge", kind=25, arg0=0x08900000, arg1=0x08900008, arg2=3, arg3=3)],
             v7_triggers("ge-draw", ge_draw=1, fired=1)),
            ([event(2, "sched", kind=3, arg1=0x110), event(3, "sched", kind=3, arg0=0x110, arg1=0x111)],
             v7_triggers("checkpoint", checkpoint={"kind": 3, "occurrence": 1, "after": 0}, fired=1)),
        ):
            with self.subTest(mode=triggers["mode"]):
                bundle = v7_bundle(events, triggers=triggers, reason="trigger", kind=events[-1]["kind"], arg0=1,
                                   classes=[events[-1]["class"]], limit=2, dropped=1)
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_differing_trigger_parameters_or_watch_ranges_are_incomparable(self):
        baseline = self._pc_triggered()
        other = self._pc_triggered()
        other["recorder"]["triggers"]["pc"] = PC_TRIGGER - 8
        other["terminal"]["arg0"] = PC_TRIGGER - 8
        other["terminal"]["sequence"] = 2
        other["events"] = other["events"][:2]
        other["recorder"]["recorded"] = 2
        with self.assertRaises(flight_diff.BundleIncomparable) as raised:
            flight_diff.diff_bundles(baseline, other, "sequence")
        self.assertTrue(any("trigger policies differ" in reason for reason in raised.exception.reasons))
        change = event(1, "watch", kind=31, arg1=0x08A00000, arg2=4, version=7)
        left = v7_bundle([change], classes=["watch"],
                         watch_range={"address": 0x08A00000, "length": 8})
        right = copy.deepcopy(left)
        right["recorder"]["watch_range"]["length"] = 4
        with self.assertRaises(flight_diff.BundleIncomparable) as raised:
            flight_diff.diff_bundles(left, right, "sequence")
        self.assertTrue(any("watch ranges differ" in reason for reason in raised.exception.reasons))

    def test_cli_names_the_trigger_and_decodes_a_watch_change(self):
        watch_range = {"address": 0x08A00000, "length": 8}
        left = v7_bundle([event(1, "watch", kind=31, arg0=0x08800100, arg1=0x08A00000, arg2=4,
                                arg3=0x11223344, version=7)],
                         triggers=v7_triggers("watch", fired=1), reason="trigger", sequence=1,
                         kind=31, arg0=0x08A00000, classes=["watch"], watch_range=watch_range)
        right = copy.deepcopy(left)
        right["events"][0]["arg3"] = 0x11223345
        with tempfile.TemporaryDirectory() as temp:
            left_path = Path(temp) / "left.json"
            right_path = Path(temp) / "right.json"
            left_path.write_text(json.dumps(left), encoding="utf-8")
            right_path.write_text(json.dumps(right), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "flight_diff.py"), str(left_path),
                 str(right_path)], capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, flight_diff.EXIT_DIVERGENCE, result.stdout + result.stderr)
        self.assertIn("trigger mode: watch", result.stdout)
        self.assertIn("kind=watch-change (31)", result.stdout)
        self.assertIn("address=0x08a00000 width=4 value=0x11223344 first-write", result.stdout)


def v8_service(sequence, kind, *, call=1, nid=0x6D212BAC, uid=0x113, value=0):
    return event(sequence, "service", kind=kind, arg0=nid, arg1=uid, arg2=call, arg3=value, version=8)


def v8_bundle(events, *, calls, open_calls=0, dropped=0, service_filter=(), limit=16):
    for number, record in enumerate(events, start=dropped + 1):
        record["sequence"] = number
        record["schema_version"] = 8
    bundle = v7_bundle(events, classes=["service"], limit=limit, dropped=dropped,
                       sequence=events[-1]["sequence"])
    for record in events:
        record["schema_version"] = 8
    bundle["schema_version"] = 8
    bundle["recorder"]["service_filter"] = list(service_filter)
    bundle["services"] = {"calls": calls, "open": open_calls, "dropped": dropped}
    return bundle


class ServiceRecordTests(unittest.TestCase):
    """Schema 8 (#5330): an import's entry, waits and return as separate records."""

    ENTRY, WAIT, END, RETURN, THREAD_END = 32, 33, 34, 35, 36

    def _waited(self):
        """A wait with callbacks: a callback was due, then the semaphore was signalled."""
        return [v8_service(1, self.ENTRY, value=0x08804010), v8_service(2, self.WAIT, value=0x115),
                v8_service(3, self.ENTRY, call=2, nid=0x3F53E640, uid=0x116),
                v8_service(4, self.END, value=250), v8_service(5, self.WAIT, value=0x115),
                v8_service(6, self.RETURN, call=2, nid=0x3F53E640, uid=0x116),
                v8_service(7, self.END, value=(1 << 30) | 5000), v8_service(8, self.RETURN)]

    def test_a_waiting_call_validates_and_reads_in_order(self):
        bundle = v8_bundle(self._waited(), calls=2)
        flight_diff.validate_bundle(bundle)
        lines = flight_diff.service_history(bundle)
        self.assertEqual([line.split()[1] for line in lines if " call=1 " in line],
                         ["service-entry", "service-wait", "service-wait-end", "service-wait",
                          "service-wait-end", "service-return"])
        self.assertTrue(all("sceKernelWaitSemaCB" in line and " uid=0x113 " in line
                            for line in lines if " call=1 " in line))
        self.assertIn("outcome=resumed waited_us=250", lines[3])
        self.assertIn("outcome=signalled waited_us=5000", lines[6])
        self.assertEqual(lines[-1], "services: calls=2 open=0 dropped=0")

    def test_the_open_call_and_its_wait_are_named(self):
        # The stall: the last thing the call did is wait, and nothing ended it.
        bundle = v8_bundle(self._waited()[:5], calls=2, open_calls=2)
        flight_diff.validate_bundle(bundle)
        lines = flight_diff.service_history(bundle)
        self.assertIn("open: call=1 sceKernelWaitSemaCB uid=0x113: waiting on object 0x115 since event 5", lines)
        self.assertIn("open: call=2 sceKernelSignalSema uid=0x116: running since event 3", lines)

    def test_a_call_whose_thread_ended_is_not_open(self):
        # One thread exits, one is terminated in its wait. Neither call returns, and neither is
        # the stalled one, which the list names alone.
        events = [v8_service(1, self.ENTRY, nid=0xAA73C935, uid=0x111),
                  v8_service(2, self.THREAD_END, nid=0xAA73C935, uid=0x111, value=0x111),
                  v8_service(3, self.ENTRY, call=2), v8_service(4, self.WAIT, call=2, value=0x115),
                  v8_service(5, self.THREAD_END, call=2, value=0x116),
                  v8_service(6, self.ENTRY, call=3, uid=0x117),
                  v8_service(7, self.WAIT, call=3, uid=0x117, value=0x115)]
        bundle = v8_bundle(events, calls=3, open_calls=1)
        flight_diff.validate_bundle(bundle)
        lines = flight_diff.service_history(bundle)
        self.assertIn("service-thread-end sceKernelExitThread nid=0xaa73c935 call=1 uid=0x111 ended_by=0x111",
                      lines[1])
        self.assertIn("call=2 uid=0x113 ended_by=0x116", lines[4])
        self.assertEqual(lines[7:], [
            "services: calls=3 open=1 dropped=0",
            "open: call=3 sceKernelWaitSemaCB uid=0x117: waiting on object 0x115 since event 7"])
        events[5].update(arg0=0x6D212BAC, arg1=0x113, arg2=2)   # an entry after the end
        with self.assertRaisesRegex(flight_diff.FlightDiffError, "cannot follow service-thread-end"):
            flight_diff.validate_bundle(bundle)

    def test_a_dropped_entry_is_a_gap_that_keeps_its_caller(self):
        bundle = v8_bundle(self._waited()[4:], calls=3, open_calls=1, dropped=4, limit=4)
        flight_diff.validate_bundle(bundle)
        lines = flight_diff.service_history(bundle)
        self.assertIn("gap: call=1 sceKernelWaitSemaCB uid=0x113: its entry was dropped", lines)
        self.assertIn("gap: call=2 sceKernelSignalSema uid=0x116: its entry was dropped", lines)
        self.assertIn("gap: 1 open calls have no retained event", lines)

    def test_inconsistent_service_records_are_malformed(self):
        def relabel(bundle):
            bundle["events"][7]["arg1"] = 0x116

        def reorder(bundle):
            bundle["events"][1]["kind"] = self.END

        def after_return(bundle):
            bundle["events"][4]["kind"] = self.RETURN

        def headless(bundle):
            bundle["events"][0]["kind"] = self.WAIT

        def outcome(bundle):
            bundle["events"][3]["arg3"] = 3 << 30

        cases = {
            "has its NID and its caller": relabel,
            "service-wait-end cannot follow service-entry": reorder,
            "service-wait-end cannot follow service-return": after_return,
            "starts at its entry": headless,
            "a wait ends resumed": outcome,
            "calls and open are the retained entries and ends": lambda b: b["services"].update(calls=3),
            "open calls are calls": lambda b: b["services"].update(open=9),
            "dropped service events": lambda b: b["services"].update(dropped=1),
            "leaves this NID out": lambda b: b["recorder"].update(service_filter=[0x3F53E640]),
            "missing required property 'services'": lambda b: b.pop("services"),
            "records the service class": lambda b: (b["recorder"].update(enabled_classes=["hle"]),
                                                   b.update(events=[], terminal={**b["terminal"], "sequence": 0},
                                                            recorder={**b["recorder"], "recorded": 0})),
        }
        for reason, mutate in cases.items():
            with self.subTest(reason=reason):
                bundle = v8_bundle(self._waited(), calls=2)
                mutate(bundle)
                with self.assertRaisesRegex(flight_diff.FlightDiffError, re.escape(reason)):
                    flight_diff.validate_bundle(bundle)

    def test_older_bundles_carry_no_service_records(self):
        for name, mutate in {
                "class": lambda b: b["recorder"]["enabled_classes"].append("service"),
                "filter": lambda b: b["recorder"].update(service_filter=[]),
                "counts": lambda b: b.update(services={"calls": 0, "open": 0, "dropped": 0})}.items():
            with self.subTest(name=name):
                bundle = v7_bundle([event(1, "sched", kind=3, version=7)], classes=["sched"])
                flight_diff.validate_bundle(bundle)
                mutate(bundle)
                with self.assertRaises(flight_diff.FlightDiffError):
                    flight_diff.validate_bundle(bundle)

    def test_different_service_filters_are_incomparable(self):
        events = [v8_service(1, self.ENTRY), v8_service(2, self.RETURN)]
        left = v8_bundle(copy.deepcopy(events), calls=1)
        self.assertIsNone(flight_diff.diff_bundles(left, copy.deepcopy(left), "sequence"))
        right = v8_bundle(copy.deepcopy(events), calls=1, service_filter=[0x6D212BAC])
        with self.assertRaisesRegex(flight_diff.BundleIncomparable, "service filters differ"):
            flight_diff.diff_bundles(left, right, "sequence")

    def test_kinds_names_and_limits_are_the_recorders(self):
        header = (ROOT / "src" / "rt" / "flight_recorder.h").read_text(encoding="utf-8")
        for name in ("ENTRY", "WAIT", "WAIT_END", "RETURN", "THREAD_END"):
            value = int(re.search(rf"SR_FLIGHT_KIND_SERVICE_{name} = (\d+)u", header).group(1))
            self.assertEqual(value, getattr(flight_diff, f"SERVICE_{name}"))
            self.assertEqual(flight_diff._kind_class(value), "service")
        limit = int(re.search(r"SR_FLIGHT_SERVICE_NIDS_MAX = (\d+)u", header).group(1))
        schema = json.loads(flight_diff.SCHEMA_PATH.read_text(encoding="utf-8"))
        recorder = schema["properties"]["recorder"]["properties"]
        self.assertEqual(recorder["service_filter"]["maxItems"], limit)
        self.assertEqual(recorder["triggers"]["properties"]["checkpoint"]["properties"]["kind"]["maximum"],
                         max(flight_diff.EVENT_KIND_NAMES))

    def test_cli_prints_one_bundles_services(self):
        with tempfile.TemporaryDirectory() as folder:
            services, older = Path(folder) / "services.json", Path(folder) / "older.json"
            services.write_text(json.dumps(v8_bundle(self._waited(), calls=2)), encoding="utf-8")
            older.write_text(json.dumps(v7_bundle([event(1, "sched", kind=3)])), encoding="utf-8")

            def run(*arguments):
                return subprocess.run([sys.executable, str(ROOT / "tools" / "flight_diff.py"), *arguments],
                                      capture_output=True, text=True, check=False)

            shown = run("--services", str(services))
            self.assertEqual(shown.returncode, 0, shown.stderr)
            self.assertIn("service-entry    sceKernelWaitSemaCB nid=0x6d212bac call=1 ", shown.stdout)
            refused = run("--services", str(older))
            self.assertEqual(refused.returncode, 2)
            self.assertIn("no service records", refused.stderr)
            self.assertEqual(run(str(services)).returncode, 2)
            self.assertEqual(run("--services", str(services), str(older)).returncode, 2)


# Host primitives that sleep, yield the host thread or wait, and the guest scheduler's own
# entry points. The recorder runs inside guest scheduling decisions, so calling any of them
# would let logging change guest-visible timing (#320 acceptance 5).
_RECORDER_FORBIDDEN_CALL = re.compile(
    r"\b(?:Sleep|SleepEx|sleep|usleep|nanosleep|clock_nanosleep|sched_yield|pthread_yield"
    r"|thrd_sleep|thrd_yield|SwitchToThread|WaitFor\w+|SDL_\w+|sr_yield|SR_YIELD"
    r"|sr_coro_\w+|sched_\w+|switch_to_scheduler)\s*\(")
# ace.h is declarations, constants and pure inline arithmetic; the recorder takes ACE_SPEC_MAX from it.
# windows.h is included on Win32 only, for MoveFileExA (the bundle's atomic replace); the call
# check above still refuses Sleep, SwitchToThread and the WaitFor* family it declares.
# The cheats stamp uses an atomic int with a compile-time requirement that it is lock-free.
_RECORDER_INCLUDES = {"flight_recorder.h", "ace.h", "recomp.h", "errno.h", "stdatomic.h", "stdio.h", "stdlib.h",
                      "string.h", "windows.h"}
_C_COMMENT_OR_LITERAL = re.compile(
    r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'", re.DOTALL)


def _strip_c_comments_and_strings(source: str) -> str:
    """Drop comments and string/char literals so prose and messages are not code."""
    return _C_COMMENT_OR_LITERAL.sub(" ", source)


def recorder_timing_findings(source: str) -> list[str]:
    """Calls and includes in flight_recorder.c that could sleep, yield or reschedule."""
    findings = []
    for include in re.findall(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', source, re.MULTILINE):
        if include not in _RECORDER_INCLUDES:
            findings.append(f"include {include}")
    code = _strip_c_comments_and_strings(source)
    findings.extend(f"call {match.group(0).rstrip('( ')}"
                    for match in _RECORDER_FORBIDDEN_CALL.finditer(code))
    return findings


class RecorderTimingTests(unittest.TestCase):
    """Issue #320 acceptance 5: capturing events adds no host sleeps or scheduling yields.

    The behavioural half is the sched selftest's flight equivalence workload (identical
    pick order and guest state with the recorder off and fully on); this is the static half.
    """

    RECORDER = ROOT / "src" / "rt" / "flight_recorder.c"

    def test_recorder_calls_no_sleep_yield_or_scheduler_entry(self):
        source = self.RECORDER.read_text(encoding="utf-8")
        self.assertEqual(recorder_timing_findings(source), [])

    def test_injected_yields_and_sleeps_are_caught(self):
        source = self.RECORDER.read_text(encoding="utf-8")
        anchor = "    s_flight_last_kind = kind;\n"
        self.assertEqual(source.count(anchor), 1, "record_locked() anchor moved")
        mutants = {
            "SDL_Delay(1u);": "call SDL_Delay",
            "SDL_DelayPrecise(1000u);": "call SDL_DelayPrecise",
            "Sleep(0);": "call Sleep",
            "sched_yield();": "call sched_yield",
            "SwitchToThread();": "call SwitchToThread",
            "sr_yield(NULL);": "call sr_yield",
            "sched_preempt();": "call sched_preempt",
        }
        for statement, finding in mutants.items():
            with self.subTest(statement=statement):
                mutant = source.replace(anchor, anchor + "    " + statement + "\n")
                self.assertIn(finding, recorder_timing_findings(mutant))
        include = "#include <string.h>\n"
        self.assertEqual(source.count(include), 1, "include anchor moved")
        mutant = source.replace(include, include + "#include <unistd.h>\n")
        self.assertIn("include unistd.h", recorder_timing_findings(mutant))

    def test_comments_and_messages_are_not_calls(self):
        clean = ('#include "flight_recorder.h"\n'
                 "/* never sleep() or sched_yield() here */\n"
                 'static void f(void) { fprintf(stderr, "SDL_Delay(1)\\n"); } // Sleep(0)\n')
        self.assertEqual(recorder_timing_findings(clean), [])


class JsonSchemaSubsetTests(unittest.TestCase):
    """tools/json_schema_subset.py, the validator flight_diff and nk_cli share."""

    def ok(self, schema, value):
        json_schema_subset.SchemaValidator(schema).validate(value)

    def bad(self, schema, value, reason=None):
        with self.assertRaises(json_schema_subset.SchemaViolation) as caught:
            json_schema_subset.SchemaValidator(schema).validate(value)
        if reason is not None:
            self.assertIn(reason, str(caught.exception))
        return caught.exception

    def test_both_shipped_schemas_are_built_and_fully_supported(self):
        for name in ("flight_recorder_schema.json", "bringup_report.schema.json"):
            schema = json.loads((ROOT / "assets" / name).read_text(encoding="utf-8"))
            json_schema_subset.SchemaValidator(schema)

    def test_type_names_and_lists(self):
        for name, good, wrong in (
            ("object", {}, []), ("array", [], {}), ("string", "x", 1), ("boolean", False, 0),
            ("integer", 3, 3.5), ("number", 3.5, "3"), ("null", None, 0),
        ):
            with self.subTest(name):
                self.ok({"type": name}, good)
                self.bad({"type": name}, wrong, f"expected {name!r}")
        self.ok({"type": ["string", "null"]}, None)
        self.bad({"type": ["string", "null"]}, 1)

    def test_a_boolean_is_never_a_number_and_an_integral_float_is_not_an_integer(self):
        for name in ("integer", "number"):
            self.bad({"type": name}, True)
        self.bad({"type": "integer"}, 1.0)
        self.bad({"type": "number", "minimum": 0}, False)
        self.ok({"minimum": 5}, True)  # minimum constrains numbers only; a boolean is not one

    def test_const_and_enum_compare_json_values(self):
        self.ok({"const": 1}, 1)
        self.ok({"const": 1}, 1.0)
        self.bad({"const": 1}, True, "expected 1")
        self.bad({"const": True}, 1)
        self.ok({"const": {"a": [1, {"b": None}]}}, {"a": [1, {"b": None}]})
        self.bad({"const": {"a": [1]}}, {"a": [True]})
        self.ok({"enum": ["a", 2, None]}, None)
        self.bad({"enum": [0, 1]}, False, "expected one of")
        self.bad({"enum": [False]}, 0)

    def test_string_keywords(self):
        self.ok({"minLength": 2, "maxLength": 3}, "ab")
        self.bad({"minLength": 2}, "a", "too short")
        self.bad({"maxLength": 3}, "abcd", "too long")
        self.ok({"maxLength": 1}, "\U0001F600")  # length counts code points
        self.ok({"minLength": 9}, 5)  # a string keyword does not touch a number

    def test_number_keywords(self):
        self.ok({"minimum": 1, "maximum": 3}, 1)
        self.ok({"minimum": 1, "maximum": 3}, 3.0)
        self.bad({"minimum": 1}, 0.5, "below its minimum")
        self.bad({"maximum": 3}, 4, "above its maximum")

    def test_array_keywords(self):
        self.ok({"minItems": 1, "maxItems": 2}, [1])
        self.bad({"minItems": 1}, [], "too short")
        self.bad({"maxItems": 1}, [1, 2], "too long")
        self.bad({"items": {"type": "integer"}}, [1, "x"], "$[1]")
        self.ok({"items": {"type": "integer"}}, [])
        self.bad({"items": False}, [0])

    def test_unique_items_follows_json_equality(self):
        schema = {"uniqueItems": True}
        self.ok(schema, [1, True, "1", None, [1], [True]])
        self.bad(schema, [1, 1.0], "not unique")
        self.bad(schema, [{"a": 1, "b": [2]}, {"b": [2], "a": 1}], "not unique")
        self.ok(schema, [{"a": 1}, {"a": True}])
        self.ok({"uniqueItems": False}, [1, 1])

    def test_object_keywords(self):
        self.bad({"required": ["a"]}, {}, "missing required property 'a'")
        self.ok({"required": ["a"]}, {"a": 0})
        self.bad({"minProperties": 1}, {}, "fewer than 1 properties")
        schema = {"properties": {"a": {"type": "integer"}}}
        self.ok(schema, {"a": 1, "extra": "anything"})
        self.bad(schema, {"a": "x"}, "$.a")
        closed = {"properties": {"a": {}}, "additionalProperties": False}
        self.ok(closed, {"a": 1})
        self.bad(closed, {"a": 1, "b": 2}, "property 'b' is not allowed")
        self.ok({"additionalProperties": True}, {"b": 2})
        typed = {"properties": {"a": {}}, "additionalProperties": {"type": "integer"}}
        self.ok(typed, {"a": "x", "b": 2})
        self.bad(typed, {"b": "x"}, "$.b")
        names = {"propertyNames": {"pattern": "^[A-Z]+$"}}
        self.ok(names, {"ABC": 1})
        self.bad(names, {"abc": 1}, "property name 'abc'")

    def test_combinators(self):
        self.ok({"allOf": [{"type": "integer"}, {"minimum": 2}]}, 2)
        self.bad({"allOf": [{"type": "integer"}, {"minimum": 2}]}, 1)
        self.ok({"not": {"type": "string"}}, 1)
        self.bad({"not": {"type": "string"}}, "x", "forbidden schema")
        conditional = {"if": {"type": "string"}, "then": {"minLength": 2}, "else": {"minimum": 10}}
        self.ok(conditional, "ab")
        self.bad(conditional, "a", "too short")
        self.ok(conditional, 10)
        self.bad(conditional, 9, "below its minimum")
        self.ok({"if": {"type": "string"}, "then": {"minLength": 2}}, 1)
        self.ok({"if": {"type": "string"}, "else": {"minimum": 2}}, "a")
        self.ok({"then": False, "else": False}, 1)  # without "if" they assert nothing

    def test_boolean_schemas(self):
        self.ok(True, {"any": "thing"})
        self.bad(False, 1, "no value is allowed")
        self.ok({"properties": {"a": True}}, {"a": 1})
        self.bad({"properties": {"a": False}}, {"a": 1})

    def test_references(self):
        schema = {
            "$defs": {"id": {"type": "string", "pattern": "^[a-z]+$"},
                      "alias": {"$ref": "#/$defs/id"}, "a/b": {"const": 1}},
            "properties": {"x": {"$ref": "#/$defs/alias"}, "y": {"$ref": "#/$defs/a~1b"}},
            "items": {"$ref": "#"},
        }
        self.ok(schema, {"x": "abc", "y": 1})
        self.bad(schema, {"x": "ABC"}, "$.x")
        self.bad(schema, {"y": 2}, "$.y")
        self.bad(schema, [{"x": 1}], "$[0].x")
        sibling = {"$defs": {"s": {"type": "string"}}, "$ref": "#/$defs/s", "minLength": 3}
        self.ok(sibling, "abc")
        self.bad(sibling, "ab", "too short")
        self.bad(sibling, 5)

    def test_bad_references_and_malformed_schemas_are_definition_errors(self):
        for schema in (
            {"$ref": "other.json#/x"}, {"$ref": "#/$defs/missing"}, {"$ref": 5},
            {"$defs": {"a": {"$ref": "#/$defs/b"}, "b": {"$ref": "#/$defs/a"}}, "$ref": "#/$defs/a"},
            {"type": "strng"}, {"type": []}, {"required": "a"}, {"minLength": -1}, {"minimum": "1"},
            {"enum": 3}, {"allOf": []}, {"allOf": {}}, {"properties": []}, {"not": 3},
            {"pattern": "("}, {"pattern": 3}, {"uniqueItems": 1}, 3, "x",
        ):
            with self.subTest(schema=schema):
                with self.assertRaises(json_schema_subset.SchemaDefinitionError):
                    json_schema_subset.SchemaValidator(schema)

    def test_a_definition_error_is_never_a_value_error(self):
        # nk_cli treats a ValueError as "this report field is invalid"; a broken schema must not hide there.
        self.assertFalse(issubclass(json_schema_subset.SchemaDefinitionError, ValueError))
        self.assertTrue(issubclass(json_schema_subset.UnsupportedKeywordError,
                                   json_schema_subset.SchemaDefinitionError))
        self.assertTrue(issubclass(json_schema_subset.SchemaViolation, ValueError))

    def test_pattern_is_an_unanchored_search(self):
        self.ok({"pattern": "[0-9]+"}, "abc123def")
        self.ok({"pattern": "^abc"}, "abcdef")
        self.bad({"pattern": "^abc"}, "xabc", "schema pattern")
        self.bad({"pattern": "^abc$"}, "abcdef")
        self.ok({"pattern": "b"}, "abc")
        self.ok({"pattern": "b"}, 5)  # a pattern constrains strings only

    def test_pattern_dollar_matches_only_at_the_end_of_the_string(self):
        # Python's "$" also matches before a trailing newline; JSON Schema (ECMA-262) does not.
        self.bad({"pattern": "^[a-f0-9]+$"}, "abc\n", "schema pattern")
        self.ok({"pattern": "^[a-f0-9]+$"}, "abc")
        self.ok({"pattern": "^[a-z$]+$"}, "a$b")  # "$" inside a class is a literal
        self.ok({"pattern": r"^a\$$"}, "a$")  # an escaped "$" is a literal
        self.bad({"pattern": r"^a\$$"}, "a\n")
        self.ok({"pattern": "(?=b$)b"}, "ab")

    def test_pattern_character_classes_are_ascii(self):
        self.ok({"pattern": r"^\d+$"}, "123")
        self.bad({"pattern": r"^\d+$"}, "٣")  # an Arabic-Indic digit
        self.bad({"pattern": r"^\w+$"}, "é")

    def test_annotations_are_accepted_and_assert_nothing(self):
        self.ok({"$schema": "https://json-schema.org/draft/2020-12/schema", "$id": "x", "$comment": "c",
                 "title": "t", "description": "d", "default": 1, "examples": [1], "type": "integer"}, 4)

    def test_every_other_keyword_is_refused_by_name_before_any_value_is_checked(self):
        for keyword, value in (
            ("oneOf", [{}]), ("anyOf", [{}]), ("patternProperties", {}), ("format", "date"),
            ("exclusiveMinimum", 0), ("exclusiveMaximum", 0), ("multipleOf", 2), ("contains", {}),
            ("dependentRequired", {}), ("unevaluatedProperties", False), ("prefixItems", []),
            ("$anchor", "a"), ("$dynamicRef", "#a"), ("contentEncoding", "base64"), ("readOnly", True),
        ):
            with self.subTest(keyword):
                with self.assertRaises(json_schema_subset.UnsupportedKeywordError) as caught:
                    json_schema_subset.SchemaValidator({"type": "object", keyword: value})
                self.assertEqual(caught.exception.keyword, keyword)
                self.assertIn(repr(keyword), str(caught.exception))
                self.assertIn("#", caught.exception.pointer)

    def test_an_unsupported_keyword_is_refused_in_a_branch_no_value_reaches(self):
        for schema, pointer in (
            ({"properties": {"a": {"oneOf": []}}}, "#/properties/a"),
            ({"items": {"anyOf": []}}, "#/items"),
            ({"allOf": [{}, {"format": "uri"}]}, "#/allOf/1"),
            ({"not": {"multipleOf": 2}}, "#/not"),
            ({"if": {}, "then": {}, "else": {"contains": {}}}, "#/else"),
            ({"$defs": {"unused": {"patternProperties": {}}}}, "#/$defs/unused"),
            ({"additionalProperties": {"oneOf": []}}, "#/additionalProperties"),
            ({"propertyNames": {"format": "x"}}, "#/propertyNames"),
        ):
            with self.subTest(pointer):
                with self.assertRaises(json_schema_subset.UnsupportedKeywordError) as caught:
                    json_schema_subset.SchemaValidator(schema)
                self.assertEqual(caught.exception.pointer, pointer)

    def test_tuple_form_items_is_refused(self):
        with self.assertRaises(json_schema_subset.SchemaDefinitionError):
            json_schema_subset.SchemaValidator({"items": [{"type": "integer"}]})

    def test_a_property_named_like_a_keyword_is_data(self):
        schema = {"properties": {"oneOf": {"type": "integer"}, "format": {}}}
        self.ok(schema, {"oneOf": 1})
        self.bad(schema, {"oneOf": "x"})

    def test_validate_checks_a_subschema_of_the_root_with_its_references(self):
        validator = json_schema_subset.SchemaValidator(
            {"$defs": {"n": {"type": "integer"}}, "properties": {"a": {"$ref": "#/$defs/n"}}})
        validator.validate(1, "report.a", {"$ref": "#/$defs/n"})
        with self.assertRaises(json_schema_subset.SchemaViolation) as caught:
            validator.validate("x", "report.a", {"$ref": "#/$defs/n"})
        self.assertEqual(caught.exception.path, "report.a")

    def test_flight_diff_reports_a_violation_as_a_flight_diff_error_with_its_path(self):
        bundle = make_bundle([event(1, "sched")])
        bundle["recorder"] = "not an object"
        with self.assertRaisesRegex(flight_diff.FlightDiffError, r"^\$\.recorder: expected "):
            flight_diff.validate_bundle(bundle)

    def test_flight_diff_refuses_a_schema_with_an_unsupported_keyword(self):
        bundle = make_bundle([event(1, "sched")])
        with self.assertRaises(json_schema_subset.UnsupportedKeywordError):
            flight_diff.validate_bundle(bundle, {"oneOf": [{}]})


if __name__ == "__main__":
    unittest.main()
