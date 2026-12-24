# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

from dataclasses import replace
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import evidence_model as evidence


COMMIT = "1" * 40
BINARY = "2" * 64
PROFILE = "3" * 64
INPUT = "4" * 64


def identity(**changes: str | None) -> evidence.EvidenceIdentity:
    values: dict[str, str | None] = {
        "source_commit": COMMIT,
        "binary_sha256": BINARY,
        "profile_sha256": PROFILE,
        "input_manifest_sha256": INPUT,
        "generated_at": "2026-07-31T10:00:00Z",
    }
    values.update(changes)
    return evidence.EvidenceIdentity(**values)  # type: ignore[arg-type]


class EvidenceModelTests(unittest.TestCase):
    def test_grade_ladder_is_fail_closed(self) -> None:
        expected = identity()
        self.assertEqual(evidence.grade(evidence.EvidenceRecord("unknown"), expected), evidence.EvidenceGrade.UNKNOWN)
        self.assertEqual(
            evidence.grade(evidence.EvidenceRecord("proxy", heuristic=True), expected),
            evidence.EvidenceGrade.HEURISTIC,
        )
        self.assertEqual(
            evidence.grade(evidence.EvidenceRecord("ran", executed=True), expected),
            evidence.EvidenceGrade.EXECUTED,
        )
        bound = evidence.EvidenceRecord("bound", executed=True, identity=expected)
        self.assertEqual(evidence.grade(bound, expected), evidence.EvidenceGrade.FRESHNESS_BOUND)
        validated = replace(bound, claim="pixels validated", content_validated=True)
        self.assertEqual(evidence.grade(validated, expected), evidence.EvidenceGrade.CONTENT_VALIDATED)

    def test_a_tainted_run_earns_no_credit_whatever_else_it_claims(self) -> None:
        """A library survey run that went on past a gap (#4011) is a lead, never evidence."""
        expected = identity()
        clean = evidence.EvidenceRecord("first frame", executed=True, content_validated=True, identity=expected)
        tainted = replace(clean, tainted=True)
        self.assertEqual(evidence.grade(clean, expected), evidence.EvidenceGrade.CONTENT_VALIDATED)
        self.assertEqual(evidence.grade(tainted, expected), evidence.EvidenceGrade.TAINTED)
        for required in (evidence.EvidenceGrade.EXECUTED, evidence.EvidenceGrade.CONTENT_VALIDATED):
            self.assertTrue(evidence.satisfies(clean, expected, required))
            self.assertFalse(evidence.satisfies(tainted, expected, required))
            self.assertEqual(evidence.completion_units([tainted], expected, required), 0)
            self.assertFalse(evidence.absence_observed(tainted, expected, route_exercised=True,
                                                       required_grade=required))
        read = evidence.EvidenceRecord.from_mapping({"claim": "ran", "executed": True, "tainted": True})
        self.assertEqual(evidence.grade(read), evidence.EvidenceGrade.TAINTED)
        with self.assertRaises(evidence.EvidenceError):
            evidence.EvidenceRecord.from_mapping({"claim": "ran", "executed": True, "tainted": "no"})

    def test_stale_identity_is_stale_and_missing_expectation_is_unknown(self) -> None:
        expected = identity()
        stale = evidence.EvidenceRecord(
            "stale",
            executed=True,
            content_validated=True,
            identity=identity(source_commit="a" * 40),
        )
        self.assertEqual(evidence.grade(stale, expected), evidence.EvidenceGrade.STALE)
        self.assertEqual(evidence.grade(replace(stale, identity=expected), None), evidence.EvidenceGrade.UNKNOWN)

    def test_identity_matches_all_exact_fields_including_timestamp(self) -> None:
        expected = identity()
        later = identity(generated_at="2026-07-31T10:01:00Z")
        self.assertFalse(later.matches(expected))
        self.assertFalse(identity(profile_sha256="f" * 64).matches(expected))
        self.assertFalse(identity(input_manifest_sha256=None).matches(expected))

    def test_completion_requires_explicit_grade(self) -> None:
        expected = identity()
        executed = evidence.EvidenceRecord("ran", executed=True)
        bound = evidence.EvidenceRecord("bound", executed=True, identity=expected)
        validated = evidence.EvidenceRecord("validated", executed=True, identity=expected, content_validated=True)
        self.assertFalse(evidence.satisfies(bound, expected))
        self.assertTrue(evidence.satisfies(bound, expected, evidence.EvidenceGrade.FRESHNESS_BOUND))
        self.assertEqual(evidence.completion_units([executed, bound, validated, validated], expected), 1)
        for invalid in (
            evidence.EvidenceGrade.STALE,
            evidence.EvidenceGrade.UNKNOWN,
            evidence.EvidenceGrade.HEURISTIC,
        ):
            with self.subTest(required=invalid):
                with self.assertRaisesRegex(evidence.EvidenceError, "EXECUTED or stronger"):
                    evidence.satisfies(validated, expected, invalid)

    def test_record_invariants_reject_inflated_claims(self) -> None:
        with self.assertRaisesRegex(evidence.EvidenceError, "requires executed"):
            evidence.EvidenceRecord("bad", content_validated=True)
        with self.assertRaisesRegex(evidence.EvidenceError, "identity-bound"):
            evidence.EvidenceRecord("bad", identity=identity())
        with self.assertRaisesRegex(evidence.EvidenceError, "heuristic evidence"):
            evidence.EvidenceRecord("bad", heuristic=True, executed=True)
        with self.assertRaisesRegex(evidence.EvidenceError, "booleans"):
            evidence.EvidenceRecord("bad", executed=1)  # type: ignore[arg-type]

    def test_strict_mapping_parsers(self) -> None:
        record = evidence.EvidenceRecord.from_mapping(
            {
                "claim": "first frame pixels",
                "executed": True,
                "content_validated": True,
                "identity": {
                    "source_commit": COMMIT,
                    "binary_sha256": BINARY,
                    "profile_sha256": PROFILE,
                    "input_manifest_sha256": INPUT,
                    "generated_at": "2026-07-31T10:00:00Z",
                },
            }
        )
        self.assertEqual(evidence.grade(record, identity()), evidence.EvidenceGrade.CONTENT_VALIDATED)
        with self.assertRaisesRegex(evidence.EvidenceError, "unknown field"):
            evidence.EvidenceRecord.from_mapping({"claim": "x", "verified": True})
        with self.assertRaisesRegex(evidence.EvidenceError, "missing required"):
            evidence.EvidenceIdentity.from_mapping({})

    def test_identity_format_validation(self) -> None:
        with self.assertRaisesRegex(evidence.EvidenceError, "source_commit"):
            identity(source_commit="ABC")
        with self.assertRaisesRegex(evidence.EvidenceError, "binary_sha256"):
            identity(binary_sha256="g" * 64)
        with self.assertRaisesRegex(evidence.EvidenceError, "ending in Z"):
            identity(generated_at="2026-07-31T10:00:00+00:00")
        with self.assertRaisesRegex(evidence.EvidenceError, "invalid RFC"):
            identity(generated_at="2026-99-99T10:00:00Z")
        with self.assertRaisesRegex(evidence.EvidenceError, "ending in Z"):
            identity(generated_at="2026-07-31Z")

    def test_milestones_require_causal_order(self) -> None:
        required = ["process-start", "runtime-ready", "first-frame", "route-complete"]
        self.assertTrue(evidence.milestones_in_order(["noise", *required, "cleanup"], required))
        self.assertFalse(
            evidence.milestones_in_order(
                ["process-start", "first-frame", "runtime-ready", "route-complete"],
                required,
            )
        )
        with self.assertRaisesRegex(evidence.EvidenceError, "unique"):
            evidence.milestones_in_order([], ["same", "same"])

    def test_absence_claim_requires_route_and_bound_evidence(self) -> None:
        expected = identity()
        bound = evidence.EvidenceRecord("no dispatch miss", executed=True, identity=expected)
        self.assertFalse(evidence.absence_observed(bound, expected, route_exercised=False))
        self.assertTrue(evidence.absence_observed(bound, expected, route_exercised=True))
        stale = replace(bound, identity=identity(binary_sha256="f" * 64))
        self.assertFalse(evidence.absence_observed(stale, expected, route_exercised=True))
        with self.assertRaisesRegex(evidence.EvidenceError, "must be a boolean"):
            evidence.absence_observed(bound, expected, route_exercised=1)  # type: ignore[arg-type]

    def test_identity_hashes_require_exact_lowercase_hex_lengths(self) -> None:
        """Callers compare identity digests directly, so uppercase or wrong-length hashes must fail closed."""
        for bad_commit in ("A" * 40, "a" * 39, "a" * 41):
            with self.subTest(source_commit=bad_commit):
                with self.assertRaisesRegex(evidence.EvidenceError, "source_commit"):
                    identity(source_commit=bad_commit)
        with self.assertRaisesRegex(evidence.EvidenceError, "binary_sha256"):
            identity(binary_sha256="A" * 64)
        for bad_profile in ("not-a-sha256", "B" * 64):
            with self.subTest(profile_sha256=bad_profile):
                with self.assertRaisesRegex(evidence.EvidenceError, "profile_sha256"):
                    identity(profile_sha256=bad_profile)
        for bad_manifest in ("not-a-sha256", "C" * 64):
            with self.subTest(input_manifest_sha256=bad_manifest):
                with self.assertRaisesRegex(evidence.EvidenceError, "input_manifest_sha256"):
                    identity(input_manifest_sha256=bad_manifest)
        self.assertIsNone(identity(input_manifest_sha256=None).input_manifest_sha256)

    def test_identity_timestamp_supports_up_to_six_fractional_digits(self) -> None:
        """RFC 3339 UTC timestamps allow up to microsecond precision and reject over-precision values."""
        self.assertEqual(
            identity(generated_at="2026-07-31T10:00:00.5Z").generated_at,
            "2026-07-31T10:00:00.5Z",
        )
        self.assertEqual(
            identity(generated_at="2026-07-31T10:00:00.123456Z").generated_at,
            "2026-07-31T10:00:00.123456Z",
        )
        with self.assertRaisesRegex(evidence.EvidenceError, "ending in Z"):
            identity(generated_at="2026-07-31T10:00:00.1234567Z")

    def test_identity_from_mapping_validates_keys_types_and_optional_manifest(self) -> None:
        """Untrusted identity payloads must allow omitting the optional manifest while rejecting unknown, missing, or non-string fields."""
        base_payload: dict[str, object] = {
            "source_commit": COMMIT,
            "binary_sha256": BINARY,
            "profile_sha256": PROFILE,
            "generated_at": "2026-07-31T10:00:00Z",
        }
        parsed = evidence.EvidenceIdentity.from_mapping(base_payload)
        self.assertIsNone(parsed.input_manifest_sha256)

        with self.assertRaisesRegex(evidence.EvidenceError, "unknown field"):
            evidence.EvidenceIdentity.from_mapping({**base_payload, "extra": "unexpected"})

        missing_timestamp = {k: v for k, v in base_payload.items() if k != "generated_at"}
        with self.assertRaisesRegex(evidence.EvidenceError, "missing required.*generated_at"):
            evidence.EvidenceIdentity.from_mapping(missing_timestamp)

        for field in ("source_commit", "input_manifest_sha256"):
            with self.subTest(field=field):
                with self.assertRaisesRegex(evidence.EvidenceError, f"identity\\.{field}: must be a string"):
                    evidence.EvidenceIdentity.from_mapping({**base_payload, field: 123})

    def test_record_claim_and_details_enforce_type_whitespace_and_length_bounds(self) -> None:
        """Claims and details are bounded, normalized strings so downstream reports cannot receive empty, padded, or oversized text."""
        max_claim = evidence.EvidenceRecord("c" * 160, details="d" * 2048)
        self.assertEqual(len(max_claim.claim), 160)
        self.assertEqual(len(max_claim.details), 2048)

        for bad_claim in ("", "   ", "c" * 161, 123):
            with self.subTest(claim=bad_claim):
                with self.assertRaisesRegex(evidence.EvidenceError, "claim: must be a non-empty string"):
                    evidence.EvidenceRecord(bad_claim)  # type: ignore[arg-type]

        for padded_claim in (" padded", "padded "):
            with self.subTest(claim=padded_claim):
                with self.assertRaisesRegex(evidence.EvidenceError, "leading or trailing whitespace"):
                    evidence.EvidenceRecord(padded_claim)

        for bad_details in ("d" * 2049, 123):
            with self.subTest(details=type(bad_details).__name__):
                with self.assertRaisesRegex(evidence.EvidenceError, "details: must be a string"):
                    evidence.EvidenceRecord("ok", details=bad_details)  # type: ignore[arg-type]

    def test_record_boolean_flags_reject_non_bool_values(self) -> None:
        """All three evidence flags must be strict booleans so truthy integers cannot silently stand in for evidence flags."""
        with self.assertRaisesRegex(evidence.EvidenceError, "booleans"):
            evidence.EvidenceRecord("bad", heuristic=1)  # type: ignore[arg-type]
        with self.assertRaisesRegex(evidence.EvidenceError, "booleans"):
            evidence.EvidenceRecord("bad", executed=True, content_validated=1)  # type: ignore[arg-type]

    def test_record_from_mapping_defaults_optional_fields_and_rejects_bad_shapes(self) -> None:
        """Record deserialization must default omitted flags fail-closed, preserve optional fields, and reject missing claim or non-object identity."""
        minimal = evidence.EvidenceRecord.from_mapping({"claim": "unverified"})
        self.assertFalse(minimal.executed)
        self.assertFalse(minimal.heuristic)
        self.assertFalse(minimal.content_validated)
        self.assertIsNone(minimal.identity)
        self.assertEqual(minimal.details, "")

        heuristic_record = evidence.EvidenceRecord.from_mapping(
            {
                "claim": "static scan",
                "heuristic": True,
                "identity": None,
                "details": "observed in disassembly",
            }
        )
        self.assertTrue(heuristic_record.heuristic)
        self.assertIsNone(heuristic_record.identity)
        self.assertEqual(heuristic_record.details, "observed in disassembly")

        with self.assertRaisesRegex(evidence.EvidenceError, "missing required field: claim"):
            evidence.EvidenceRecord.from_mapping({})
        with self.assertRaisesRegex(evidence.EvidenceError, "must be an object or null"):
            evidence.EvidenceRecord.from_mapping({"claim": "x", "identity": "not-an-object"})

    def test_grade_order_and_unbound_records_without_expected_identity(self) -> None:
        """Grade ordering is strictly monotonic, and heuristic or unbound executed records keep their grade even when no expected identity is supplied."""
        ladder = [
            evidence.EvidenceGrade.STALE,
            evidence.EvidenceGrade.UNKNOWN,
            evidence.EvidenceGrade.HEURISTIC,
            evidence.EvidenceGrade.EXECUTED,
            evidence.EvidenceGrade.FRESHNESS_BOUND,
            evidence.EvidenceGrade.CONTENT_VALIDATED,
        ]
        self.assertEqual(ladder, sorted(ladder))
        self.assertEqual(len(set(ladder)), len(ladder))

        self.assertEqual(
            evidence.grade(evidence.EvidenceRecord("proxy", heuristic=True), None),
            evidence.EvidenceGrade.HEURISTIC,
        )
        self.assertEqual(
            evidence.grade(evidence.EvidenceRecord("ran", executed=True), None),
            evidence.EvidenceGrade.EXECUTED,
        )

    def test_satisfies_and_completion_units_honor_explicit_required_grade(self) -> None:
        """Callers must be able to require EXECUTED as the minimum completion floor and pass custom grades to completion_units."""
        expected = identity()
        executed = evidence.EvidenceRecord("ran", executed=True)
        bound = evidence.EvidenceRecord("bound", executed=True, identity=expected)
        validated = evidence.EvidenceRecord("validated", executed=True, identity=expected, content_validated=True)

        self.assertTrue(evidence.satisfies(executed, expected, evidence.EvidenceGrade.EXECUTED))
        self.assertEqual(
            evidence.completion_units([executed, bound, validated], expected, evidence.EvidenceGrade.FRESHNESS_BOUND),
            2,
        )
        self.assertEqual(
            evidence.completion_units([executed, bound, validated], expected, evidence.EvidenceGrade.EXECUTED),
            3,
        )

    def test_milestones_in_order_allows_interleaved_noise_and_empty_requirements(self) -> None:
        """Ordered subsequence matching must tolerate interleaved non-milestone events and treat an empty requirement list as satisfied."""
        required = ["process-start", "runtime-ready", "first-frame"]
        observed = ["process-start", "log-a", "runtime-ready", "log-b", "first-frame"]
        self.assertTrue(evidence.milestones_in_order(observed, required))
        self.assertTrue(evidence.milestones_in_order([], []))
        self.assertTrue(evidence.milestones_in_order(["noise"], []))

    def test_absence_observed_requires_freshness_bound_by_default_and_honors_override(self) -> None:
        """Absence claims must reject unbound executed records by default and enforce stricter explicit required_grade overrides."""
        expected = identity()
        executed = evidence.EvidenceRecord("no crash", executed=True)
        bound = evidence.EvidenceRecord("no crash", executed=True, identity=expected)
        validated = replace(bound, content_validated=True)

        self.assertFalse(evidence.absence_observed(executed, expected, route_exercised=True))
        self.assertFalse(
            evidence.absence_observed(
                bound,
                expected,
                route_exercised=True,
                required_grade=evidence.EvidenceGrade.CONTENT_VALIDATED,
            )
        )
        self.assertTrue(
            evidence.absence_observed(
                validated,
                expected,
                route_exercised=True,
                required_grade=evidence.EvidenceGrade.CONTENT_VALIDATED,
            )
        )

    def test_completion_units_and_absence_observed_refuse_a_grade_below_executed(self) -> None:
        """A requirement below EXECUTED is refused even when no record or route reaches satisfies()."""
        expected = identity()
        bound = evidence.EvidenceRecord("no crash", executed=True, identity=expected)

        for invalid in (
            evidence.EvidenceGrade.STALE,
            evidence.EvidenceGrade.UNKNOWN,
            evidence.EvidenceGrade.HEURISTIC,
        ):
            with self.subTest(required=invalid):
                with self.assertRaisesRegex(evidence.EvidenceError, "EXECUTED or stronger"):
                    evidence.completion_units([], expected, invalid)
                with self.assertRaisesRegex(evidence.EvidenceError, "EXECUTED or stronger"):
                    evidence.absence_observed(
                        bound,
                        expected,
                        route_exercised=False,
                        required_grade=invalid,
                    )

        self.assertEqual(evidence.completion_units([], expected, evidence.EvidenceGrade.EXECUTED), 0)
        self.assertFalse(
            evidence.absence_observed(
                bound,
                expected,
                route_exercised=False,
                required_grade=evidence.EvidenceGrade.EXECUTED,
            )
        )


if __name__ == "__main__":
    unittest.main()
