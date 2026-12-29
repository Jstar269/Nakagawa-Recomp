#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Structural gate for docs/provenance/IMPLEMENTATION_PROVENANCE.json.

The ledger is a human judgment; this gate cannot check whether a classification
is honest.  What it can check is that the ledger stays complete and internally
consistent as the tree moves:

- every tracked file under ``src/`` is covered by exactly one record;
- every classification comes from the closed vocabulary;
- no file whose header declares ``Derived from <project>`` sits in a record
  classified ``project-authored-independent``;
- every record naming an upstream project also records a license;
- every finding referenced from a record's ``uncertainty`` text exists.

Classification is also fail-closed: an implementation-bearing path with no
path-specific record resolves to ``unresolved``, wildcard records such as
``tools/*`` are never expanded, and the generator refuses to write release
evidence while any included path is unresolved.

Run directly or through ``python -m unittest discover -s tools``.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from typing import Any, ClassVar, cast
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from public_export import (  # noqa: E402
    EXPORT_CONTROL_OMITTED_FIELDS, build_control_document, build_document, index_files,
)


def assert_committed_control(case: unittest.TestCase, export: dict) -> None:
    """The committed ``PUBLIC_EXPORT.json`` is a policy-derived control.

    It deliberately carries no tree-wide digest, no file count, and no commit
    id.  Those describe one instant of the whole tree, and committing them is
    what made every unrelated merge conflict with every open pull request.  The
    publication audit and the trusted attestation recompute all of them from
    the exact bytes and refuse a declared value that disagrees, so a committed
    control cannot go stale in a way that hides anything.
    """
    for field in EXPORT_CONTROL_OMITTED_FIELDS:
        case.assertNotIn(field, export, f"{field} must not be committed")
    case.assertNotIn("policy_sha256", export, "the policy digest is recomputed, not committed")
    case.assertIn("profile", export)
    case.assertIn("policy_version", export)
    case.assertIn("excluded_paths", export)
    case.assertIn("tree_derived_fields", export)

from build_public_export import public_safe_excluded_paths  # noqa: E402
from nk_core.git_isolation import isolated_git_env, run_git  # noqa: E402
import enhancement_package  # noqa: E402
import provenance_ledger  # noqa: E402
import publication_policy  # noqa: E402
LEDGER = ROOT / "docs" / "provenance" / "IMPLEMENTATION_PROVENANCE.json"
PUBLIC_LEDGER = ROOT / "assets" / "public_provenance_ledger.json"
REFRESH_TOOL = ROOT / "tools" / "provenance_ledger.py"
AUDIT_TOOL = ROOT / "tools" / "publish_audit.py"

VOCABULARY = {
    "project-authored-independent",
    "behavior-informed",
    "derived-translated",
    "derived-data",
    "generated-project-owned",
    "upstream-third-party",
    "unresolved",
}

REPLACEMENT_STATES = {
    "not-started",
    "specified",
    "in-progress",
    "replaced",
    "blocked",
    "not-applicable",
}

DERIVED_HEADER = re.compile(r"Derived from\s+(\S+)", re.IGNORECASE)
FINDING_REF = re.compile(r"\b(PROV-F\d+|IND-\d+)\b")

# Extensions whose leading comment block is a provenance header we can read.
SOURCE_SUFFIXES = {".c", ".h", ".cpp", ".hpp", ".py"}


def tracked_files(prefix: str) -> list[str]:
    out = subprocess.run(
        ["git", "ls-files", prefix],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
    )
    return [line for line in out.stdout.splitlines() if line.strip()]


def load_ledger() -> dict[str, Any]:
    if LEDGER.is_file():
        return cast(dict[str, Any], json.loads(LEDGER.read_text(encoding="utf-8")))
    return cast(dict[str, Any], json.loads(PUBLIC_LEDGER.read_text(encoding="utf-8")))


#: The checks below that read only the detailed ledger have no public fallback, so without
#: that private input they are counted as skipped, never reported as passing.
PRIVATE_LEDGER_SKIP = "PRIVATE_INPUT: detailed implementation ledger not present"
PRIVATE_LEDGER_ONLY_TESTS = (
    "test_replacement_states_are_known",
    "test_named_upstream_carries_a_license",
    "test_derived_headers_are_not_called_independent",
)


class ProvenanceLedgerTest(unittest.TestCase):
    ledger: ClassVar[dict[str, Any]]
    public_only: ClassVar[bool]
    records: ClassVar[list[dict[str, Any]]]
    public_entries: ClassVar[list[dict[str, Any]]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.ledger = load_ledger()
        cls.public_only = not LEDGER.is_file()
        cls.records = cls.ledger.get("records", [])
        cls.public_entries = cls.ledger.get("entries", [])

    def test_private_ledger_checks_skip_by_name_without_the_ledger(self) -> None:
        result = unittest.TestResult()
        with mock.patch.object(type(self), "public_only", True):
            for name in PRIVATE_LEDGER_ONLY_TESTS:
                type(self)(name).run(result)
        self.assertEqual(result.testsRun, len(PRIVATE_LEDGER_ONLY_TESTS))
        self.assertEqual(result.failures + result.errors, [])
        self.assertEqual(
            sorted((case._testMethodName, reason) for case, reason in result.skipped),
            sorted((name, PRIVATE_LEDGER_SKIP) for name in PRIVATE_LEDGER_ONLY_TESTS),
        )

    def test_vocabulary_matches_model(self) -> None:
        if self.public_only:
            self.assertEqual(
                set(self.ledger["classification_vocabulary"]),
                {
                    "project_authored_attested",
                    "upstream_derived",
                    "generated_from_public_source",
                    "synthetic_fixture",
                    "public_factual_metadata",
                    "reviewed_configuration",
                    "reviewed_documentation",
                    "reviewed_other",
                    "unresolved",
                },
            )
            return
        self.assertEqual(set(self.ledger["vocabulary"]), VOCABULARY)

    def test_record_ids_unique(self) -> None:
        if self.public_only:
            paths = [entry.get("path") for entry in self.public_entries]
            self.assertEqual(len(paths), len(set(paths)), "duplicate public ledger path")
            return
        ids = [r["id"] for r in self.records]
        self.assertEqual(len(ids), len(set(ids)), "duplicate record id")

    def test_classifications_are_in_vocabulary(self) -> None:
        if self.public_only:
            allowed = set(self.ledger["classification_vocabulary"])
            for entry in self.public_entries:
                self.assertIn(entry.get("classification"), allowed, entry.get("path"))
            return
        for rec in self.records:
            self.assertIn(
                rec["classification"],
                VOCABULARY,
                f"{rec['id']}: classification outside the closed vocabulary",
            )

    def test_replacement_states_are_known(self) -> None:
        if self.public_only:
            self.skipTest(PRIVATE_LEDGER_SKIP)
        for rec in self.records:
            self.assertIn(
                rec["replacement_state"],
                REPLACEMENT_STATES,
                f"{rec['id']}: unknown replacement_state",
            )

    def test_named_upstream_carries_a_license(self) -> None:
        if self.public_only:
            self.skipTest(PRIVATE_LEDGER_SKIP)
        for rec in self.records:
            if rec.get("upstream"):
                self.assertIn(
                    rec["upstream"],
                    self.ledger["upstreams"],
                    f"{rec['id']}: upstream not declared in the upstreams map",
                )
                self.assertTrue(
                    rec.get("upstream_license"),
                    f"{rec['id']}: names an upstream but records no license",
                )

    def test_every_src_file_is_covered_exactly_once(self) -> None:
        if self.public_only:
            policy = json.loads((ROOT / "assets" / "public_source_profile.json").read_text(encoding="utf-8"))
            included = set(policy["include_paths"])
            public_paths = {entry.get("path") for entry in self.public_entries}
            src_paths = set(tracked_files("src")) & included
            self.assertEqual(src_paths, public_paths & set(tracked_files("src")))
            return
        covered: dict[str, list[str]] = {}
        for rec in self.records:
            for path in rec["paths"]:
                if path.endswith("/*"):
                    continue
                covered.setdefault(path, []).append(rec["id"])

        missing = []
        for path in tracked_files("src"):
            owners = covered.get(path, [])
            if not owners:
                missing.append(path)
            else:
                self.assertEqual(
                    len(owners),
                    1,
                    f"{path}: claimed by multiple records {owners}",
                )
        self.assertEqual(
            missing,
            [],
            "tracked src/ files with no provenance record: "
            + ", ".join(missing),
        )

    def test_no_ledger_path_is_stale(self) -> None:
        if self.public_only:
            tracked = set(tracked_files("."))
            # The public ledger is a generated snapshot; the maintainer-side
            # export is what removes a deleted public path from it. Until that
            # regeneration lands, a ledger entry for a path this change deletes
            # is expected, not stale, so only the tracked-files assertion below
            # still guards against tracked-but-unrecorded files.
            for entry in self.public_entries:
                path = cast(str, entry.get("path"))
                if not (ROOT / path).exists():
                    continue
                self.assertIn(path, tracked, path)
            return
        tracked = set(tracked_files("src")) | set(tracked_files("tools"))
        tracked |= set(tracked_files("assets")) | set(tracked_files("font"))
        tracked |= set(tracked_files("third_party/licenses"))
        tracked |= set(tracked_files("tests/fixtures"))
        # In a materialized public-safe export the profile-excluded components
        # are absent by design, so the ledger legitimately outlives them. Every
        # other ledger path is still required to be tracked.
        # Ask the canonical policy whether a path is excluded. The generated
        # export cannot answer this for glob-matched paths, and the policy is the
        # authority in any case.
        import publication_policy

        _policy = publication_policy.load_policy(ROOT / "assets" / "public_source_profile.json")
        excluded = public_safe_excluded_paths(ROOT)
        stale = []
        for rec in self.records:
            for path in rec["paths"]:
                if path.endswith("/*"):
                    continue
                if path in excluded or _policy.resolve(path).is_excluded:
                    continue
                if path not in tracked:
                    stale.append(f"{rec['id']}:{path}")
        self.assertEqual(stale, [], "ledger references untracked paths: " + ", ".join(stale))

    def test_derived_headers_are_not_called_independent(self) -> None:
        """A file that says it is derived may not sit in an 'independent' record."""
        if self.public_only:
            self.skipTest(PRIVATE_LEDGER_SKIP)
        by_path = {}
        for rec in self.records:
            for path in rec["paths"]:
                by_path[path] = rec

        offenders = []
        for path in tracked_files("src"):
            if Path(path).suffix not in SOURCE_SUFFIXES:
                continue
            text = (ROOT / path).read_text(encoding="utf-8", errors="replace")
            head = "\n".join(text.splitlines()[:12])
            if not DERIVED_HEADER.search(head):
                continue
            rec = cast(dict[str, Any], by_path.get(path))
            self.assertIsNotNone(rec, f"{path}: declares derivation but has no record")
            if rec["classification"] == "project-authored-independent":
                offenders.append(f"{path} -> {rec['id']}")
        self.assertEqual(
            offenders,
            [],
            "files declaring derivation inside a project-authored-independent record: "
            + ", ".join(offenders),
        )

    def test_finding_references_resolve(self) -> None:
        if self.public_only:
            for entry in self.public_entries:
                self.assertTrue(entry.get("evidence"), entry.get("path"))
            return
        known = {f["id"] for f in self.ledger["findings"]}
        model = ROOT / "docs" / "provenance" / "INDEPENDENCE_MODEL.md"
        model_text = model.read_text(encoding="utf-8") if model.exists() else ""
        known |= set(FINDING_REF.findall(model_text))

        unknown = set()
        for rec in self.records:
            for note in rec.get("uncertainty", []):
                for ref in FINDING_REF.findall(note):
                    if ref not in known:
                        unknown.add(f"{rec['id']}:{ref}")
        self.assertEqual(
            unknown,
            set(),
            "records cite identifiers that exist nowhere: " + ", ".join(sorted(unknown)),
        )

    def test_findings_are_well_formed(self) -> None:
        if self.public_only:
            self.assertTrue(self.public_entries, "public provenance ledger must not be empty")
            for entry in self.public_entries:
                # The committed ledger carries claims only (#1673); content is bound by the
                # hosted attestation's regeneration, so no entry may carry a hash.
                self.assertNotIn("sha256", entry, entry.get("path"))
                self.assertNotEqual(entry.get("classification"), "unresolved", entry.get("path"))
            return
        for finding in self.ledger["findings"]:
            for field in ("id", "severity", "title", "detail", "action"):
                self.assertTrue(
                    finding.get(field),
                    f"{finding.get('id', '<no id>')}: missing {field}",
                )
                self.assertIn(finding["severity"], {"low", "medium", "high"})


class ProvenanceLedgerGeneratorTest(unittest.TestCase):
    def test_external_detailed_ledger_is_read_without_recording_its_path(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            detailed = Path(temp_dir) / "private-evidence.json"
            detailed.write_text(
                json.dumps(
                    {
                        "records": [
                            {
                                "id": "PROV-TEST",
                                "classification": "project-authored-independent",
                                "paths": ["src/example.c"],
                            }
                        ]
                    }
                ),
                encoding="utf-8",
            )
            records = provenance_ledger._implementation_records(detailed)
        self.assertEqual(records["src/example.c"]["id"], "PROV-TEST")
        self.assertNotIn(str(detailed), json.dumps(records))


class ProvenanceFailClosedTest(unittest.TestCase):
    """Adversarial suite for fail-closed provenance classification.

    Every fixture is synthetic.  These tests pin the P0 property: an
    implementation-bearing path may never receive a
    ``project_authored_attested`` classification merely because no specific
    record exists, neither the historical ``tools/*`` wildcard nor a policy
    edit may self-authorize one, and release evidence may not be generated
    while any included path is unresolved.
    """

    # -- classification ------------------------------------------------------

    def test_new_unrecorded_src_c_file_is_unresolved(self) -> None:
        cls, evidence = provenance_ledger._class_for("src/rt/new_widget.c", None)
        self.assertEqual(cls, "unresolved")
        self.assertEqual(evidence["source"], "missing path-specific provenance record")
        self.assertNotEqual(cls, "project_authored_attested")

    def test_new_unrecorded_src_header_is_unresolved(self) -> None:
        cls, _ = provenance_ledger._class_for("src/rt/new_widget.h", None)
        self.assertEqual(cls, "unresolved")

    def test_new_unrecorded_implementation_tool_is_unresolved(self) -> None:
        cls, _ = provenance_ledger._class_for("tools/brand_new_tool.py", None)
        self.assertEqual(cls, "unresolved")

    def test_unrecorded_root_script_is_unresolved(self) -> None:
        cls, _ = provenance_ledger._class_for("nk.ps1", None)
        self.assertEqual(cls, "unresolved")

    def test_source_implementation_is_not_wholesale_configuration(self) -> None:
        self.assertEqual(provenance_ledger._class_for("src/lib/new_module.ts", None)[0], "unresolved")
        self.assertEqual(provenance_ledger._class_for("src/api/route.ts", None)[0], "unresolved")
        self.assertEqual(provenance_ledger._class_for("project/package.json", None)[0], "reviewed_configuration")
        self.assertEqual(provenance_ledger._class_for("project/tool.config.ts", None)[0], "reviewed_configuration")

    def test_docs_config_fixture_metadata_rules_are_preserved(self) -> None:
        cases = {
            "docs/ARCHITECTURE.md": "reviewed_documentation",
            "tools/README.md": "reviewed_documentation",
            "src/rt/atrac3p/PROVENANCE.md": "reviewed_documentation",
            "README.md": "reviewed_documentation",
            "LICENSE": "reviewed_documentation",
            ".clang-format": "reviewed_configuration",
            ".gitignore": "reviewed_configuration",
            "Makefile": "reviewed_configuration",
            "mk/build_common.mk": "reviewed_configuration",
            ".github/workflows/ci.yml": "reviewed_configuration",
            "pyproject.toml": "reviewed_configuration",
            "assets/example-lock.json": "reviewed_configuration",
            "db/schema.prisma": "reviewed_configuration",
            # The fixture tree under tests/ has the fixture class, whatever the suffix rules
            # below would say (documentation, configuration) or not say. The root fixtures/
            # folder, where the tree used to live, keeps the class too: a refresh classes the
            # entries of its trusted base with the same rule, and a base can still carry them.
            "tests/fixtures/psp_oracle/probe.c": "synthetic_fixture",
            "fixtures/psp_oracle/probe.c": "synthetic_fixture",
            "fixtures/psp_oracle/mutex_imports.S": "synthetic_fixture",
            "fixtures/psp_oracle/README.md": "synthetic_fixture",
            "tests/fixtures/psp_oracle/README.md": "synthetic_fixture",
            "tests/fixtures/psp_oracle/ge_corpus.json": "synthetic_fixture",
            "tests/fixtures/psp_oracle/mutex_imports.S": "synthetic_fixture",
            "tests/fixtures/nk_ui/library.golden": "synthetic_fixture",
            "tests/fixtures/fonts/gudea/Gudea-Regular.ttf": "synthetic_fixture",
            # Only the fixture tree: another file under tests/ gets no class from its folder.
            "tests/native/probe.dat": "unresolved",
            "tests/fixtures.dat": "unresolved",
            "tools/test_gen_nidnames.py": "synthetic_fixture",
            "assets/titles/synthetic.json": "public_factual_metadata",
        }
        for path, expected in cases.items():
            with self.subTest(path=path):
                self.assertEqual(provenance_ledger._class_for(path, None)[0], expected, path)

    def test_explicit_unresolved_record_stays_unresolved(self) -> None:
        record = {"id": "PROV-X", "classification": "unresolved", "evidence_tier": "N"}
        cls, evidence = provenance_ledger._class_for("src/rt/thing.c", record)
        self.assertEqual(cls, "unresolved")
        self.assertEqual(evidence["record_id"], "PROV-X")
        self.assertIn("reason", evidence)

    def test_specific_record_wins_over_deterministic_rules(self) -> None:
        record = {
            "id": "PROV-UPSTREAM", "classification": "upstream-third-party",
            "evidence_tier": "S", "upstream": "ffmpeg", "upstream_license": "LGPL-2.1-or-later",
        }
        cls, evidence = provenance_ledger._class_for("docs/whatever.md", record)
        self.assertEqual(cls, "upstream_derived")
        self.assertEqual(evidence["record_id"], "PROV-UPSTREAM")

    def test_is_implementation_path(self) -> None:
        for impl in ("src/rt/x.c", "tools/x.py", "nk.ps1", "tools/nk_manager.ps1",
                     "src/lib/x.ts", "tools/scripts/run.mjs"):
            with self.subTest(impl=impl):
                self.assertTrue(provenance_ledger.is_implementation_path(impl), impl)
        for not_impl in ("docs/x.md", "Makefile", "mk/build_common.mk", "assets/titles/x.json",
                         ".gitignore", "project/package.json"):
            with self.subTest(not_impl=not_impl):
                self.assertFalse(provenance_ledger.is_implementation_path(not_impl), not_impl)

    # -- wildcard semantics --------------------------------------------------

    def test_historical_tools_wildcard_is_never_expanded(self) -> None:
        """A `tools/*` record must not cover any path, old or new."""
        detailed = {"records": [
            {"id": "tooling-general", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["tools/*"]},
            {"id": "PROV-SPECIFIC", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["tools/specific_tool.py"]},
        ]}
        with tempfile.TemporaryDirectory() as temp_dir:
            ledger = Path(temp_dir) / "detailed.json"
            ledger.write_text(json.dumps(detailed), encoding="utf-8")
            records = provenance_ledger._implementation_records(ledger)
        self.assertEqual(set(records), {"tools/specific_tool.py"})
        new_tool = "tools/brand_new_tool.py"
        self.assertIsNone(records.get(new_tool))
        cls, evidence = provenance_ledger._class_for(new_tool, records.get(new_tool))
        self.assertEqual(cls, "unresolved")
        self.assertEqual(evidence["source"], "missing path-specific provenance record")

    def test_missing_detailed_ledger_is_empty_not_synthesized(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            records = provenance_ledger._implementation_records(Path(temp_dir) / "absent.json")
        self.assertEqual(records, {})

    def test_missing_detailed_ledger_refuses_generation(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            output = Path(temp_dir) / "ledger.json"
            with self.assertRaises(RuntimeError):
                provenance_ledger.build_ledger(
                    output, implementation_ledger=Path(temp_dir) / "absent.json"
                )
            self.assertFalse(output.exists())

    # -- hermetic generator --------------------------------------------------

    def _hermetic_repo(self, files: dict[str, str], include: list[str]) -> tuple[Path, Path]:
        """A tiny real Git repo with a synthetic policy and tracked files."""
        repo = Path(self.enterContext(tempfile.TemporaryDirectory())) / "repo"
        repo.mkdir()
        for argv in (("init", "-q", "."),):
            run_git(argv, cwd=repo, check=True, capture_output=True)
        policy = repo / "assets" / "public_source_profile.json"
        policy.parent.mkdir(parents=True, exist_ok=True)
        policy.write_text(
            json.dumps({"name": "hermetic-profile", "include_paths": sorted(include)}),
            encoding="utf-8",
        )
        for rel, text in files.items():
            target = repo / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding="utf-8", newline="\n")
        run_git(["-c", "core.autocrlf=false", "add", "-A"], cwd=repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "init"], cwd=repo, check=True, capture_output=True)
        return repo, policy

    def _detailed_ledger(self, repo: Path, records: list[dict]) -> Path:
        detailed = repo.parent / "detailed-implementation-ledger.json"
        detailed.write_text(json.dumps({"records": records}), encoding="utf-8")
        return detailed

    def _run_build_ledger(
        self, repo: Path, policy: Path, detailed: Path, output: Path
    ) -> dict[str, Any]:
        with mock.patch.object(provenance_ledger, "ROOT", repo), \
             mock.patch.object(provenance_ledger, "POLICY_PATH", policy):
            return cast(
                dict[str, Any],
                provenance_ledger.build_ledger(output, implementation_ledger=detailed),
            )

    def test_generation_refuses_unrecorded_implementation_path(self) -> None:
        repo, policy = self._hermetic_repo(
            {"src/new_widget.c": "// synthetic fixture\nint x(void){return 0;}\n",
             "tools/helper.py": "# synthetic fixture\n",
             "docs/guide.md": "# synthetic fixture\n"},
            ["src/new_widget.c", "tools/helper.py", "docs/guide.md"],
        )
        detailed = self._detailed_ledger(repo, [
            {"id": "PROV-HELPER", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["tools/helper.py"]},
        ])
        output = repo.parent / "out" / "public_provenance_ledger.json"
        with self.assertRaises(RuntimeError) as ctx:
            self._run_build_ledger(repo, policy, detailed, output)
        self.assertIn("src/new_widget.c", str(ctx.exception))
        self.assertFalse(output.exists())

    def test_policy_edit_plus_regeneration_cannot_self_authorize(self) -> None:
        """Adding a source to the policy and regenerating must fail without a record."""
        repo, policy = self._hermetic_repo(
            {"src/new_widget.c": "// synthetic fixture\n"}, ["src/new_widget.c"]
        )
        detailed = self._detailed_ledger(repo, [])
        output = repo.parent / "out" / "public_provenance_ledger.json"
        with self.assertRaises(RuntimeError) as ctx:
            self._run_build_ledger(repo, policy, detailed, output)
        self.assertIn("src/new_widget.c", str(ctx.exception))
        self.assertFalse(output.exists())

    def test_generation_refuses_explicit_unresolved_record(self) -> None:
        repo, policy = self._hermetic_repo(
            {"src/thing.c": "// synthetic fixture\n"}, ["src/thing.c"]
        )
        detailed = self._detailed_ledger(repo, [
            {"id": "PROV-UNRESOLVED", "classification": "unresolved",
             "evidence_tier": "N", "paths": ["src/thing.c"]},
        ])
        output = repo.parent / "out" / "public_provenance_ledger.json"
        with self.assertRaises(RuntimeError) as ctx:
            self._run_build_ledger(repo, policy, detailed, output)
        self.assertIn("src/thing.c", str(ctx.exception))

    def test_regeneration_is_deterministic_and_byte_identical(self) -> None:
        repo, policy = self._hermetic_repo(
            {"src/new_widget.c": "// synthetic fixture\nint x(void){return 0;}\n",
             "tools/helper.py": "# synthetic fixture\n",
             "docs/guide.md": "# synthetic fixture\n",
             "Makefile": "all:\n\t@echo hi\n"},
            ["src/new_widget.c", "tools/helper.py", "docs/guide.md", "Makefile"],
        )
        detailed = self._detailed_ledger(repo, [
            {"id": "PROV-WIDGET", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["src/new_widget.c"]},
            {"id": "PROV-HELPER", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["tools/helper.py"]},
        ])
        out1 = repo.parent / "out1" / "public_provenance_ledger.json"
        out2 = repo.parent / "out2" / "public_provenance_ledger.json"
        self._run_build_ledger(repo, policy, detailed, out1)
        self._run_build_ledger(repo, policy, detailed, out2)
        self.assertEqual(out1.read_bytes(), out2.read_bytes())
        document = json.loads(out1.read_text(encoding="utf-8"))
        by_path = {e["path"]: e for e in document["entries"]}
        self.assertEqual(by_path["src/new_widget.c"]["classification"], "project_authored_attested")
        self.assertEqual(by_path["tools/helper.py"]["classification"], "project_authored_attested")
        self.assertEqual(by_path["Makefile"]["classification"], "reviewed_configuration")
        self.assertEqual(by_path["docs/guide.md"]["classification"], "reviewed_documentation")
        # Hash the exact bytes that were committed (the index blob), not the
        # working tree copy, which Git may have re-encoded with CRLF on Windows.
        expected_hash = hashlib.sha256(
            "// synthetic fixture\nint x(void){return 0;}\n".encode("utf-8")
        ).hexdigest()
        self.assertEqual(by_path["src/new_widget.c"]["sha256"], expected_hash)

    def test_a_non_ascii_tracked_path_keeps_its_ledger_entry(self) -> None:
        """FAILING_BEFORE: ls-files C-quoted the name, so it matched no policy path and
        build_ledger dropped the entry without an error."""
        name = "docs/café.md"
        repo, policy = self._hermetic_repo({name: "# synthetic fixture\n"}, [name])
        output = repo.parent / "out" / "public_provenance_ledger.json"
        document = self._run_build_ledger(repo, policy, self._detailed_ledger(repo, []), output)
        self.assertEqual([entry["path"] for entry in document["entries"]], [name])
        self.assertEqual(document["entries"][0]["sha256"],
                         hashlib.sha256(b"# synthetic fixture\n").hexdigest())

    def test_a_tracked_file_missing_from_the_worktree_is_hashed_from_the_index(self) -> None:
        """FAILING_BEFORE: the ``dict.get`` default read the worktree copy first, so a
        tracked file deleted from the worktree raised FileNotFoundError."""
        repo, policy = self._hermetic_repo(
            {"docs/guide.md": "# synthetic fixture\n"}, ["docs/guide.md"])
        (repo / "docs" / "guide.md").unlink()
        output = repo.parent / "out" / "public_provenance_ledger.json"
        document = self._run_build_ledger(repo, policy, self._detailed_ledger(repo, []), output)
        self.assertEqual(document["entries"][0]["sha256"],
                         hashlib.sha256(b"# synthetic fixture\n").hexdigest())

    def _stage_blob(self, repo: Path, path: str, content: bytes) -> None:
        """Put ``path`` in the index only, so its name never meets a host filesystem."""
        sha = run_git(["hash-object", "-w", "--stdin"], cwd=repo, input=content,
                      check=True, capture_output=True).stdout.decode("ascii").strip()
        run_git(["update-index", "--add", "--cacheinfo", f"100644,{sha},{path}"],
                cwd=repo, check=True, capture_output=True)

    def test_a_tracked_path_with_a_leading_space_is_hashed_under_its_own_name(self) -> None:
        """FAILING_BEFORE: ``split(None, 3)`` stripped the leading space, so the blob was
        keyed ``docs/lead.md`` and build_ledger stopped with 'tracked path has no index
        blob: " docs/lead.md"'."""
        name = " docs/lead.md"
        repo, policy = self._hermetic_repo({}, [name])
        self._stage_blob(repo, name, b"# synthetic fixture\n")
        output = repo.parent / "out" / "public_provenance_ledger.json"
        document = self._run_build_ledger(repo, policy, self._detailed_ledger(repo, []), output)
        self.assertEqual([entry["path"] for entry in document["entries"]], [name])
        self.assertEqual(document["entries"][0]["sha256"],
                         hashlib.sha256(b"# synthetic fixture\n").hexdigest())

    def test_a_gitlink_in_the_index_does_not_shift_later_paths(self) -> None:
        """FAILING_BEFORE: a non-blob header was skipped without its payload, so the
        commit's body was read as the next path's header and build_ledger stopped with
        'tracked path has no index blob: tools/z.md'."""
        repo, policy = self._hermetic_repo(
            {"docs/a.md": "# synthetic fixture a\n", "tools/z.md": "# synthetic fixture z\n"},
            ["docs/a.md", "tools/z.md"],
        )
        head = run_git(["rev-parse", "HEAD"], cwd=repo, check=True,
                       capture_output=True).stdout.decode("ascii").strip()
        run_git(["update-index", "--add", "--cacheinfo", f"160000,{head},sub"],
                cwd=repo, check=True, capture_output=True)
        output = repo.parent / "out" / "public_provenance_ledger.json"
        document = self._run_build_ledger(repo, policy, self._detailed_ledger(repo, []), output)
        by_path = {entry["path"]: entry["sha256"] for entry in document["entries"]}
        self.assertEqual(by_path, {
            "docs/a.md": hashlib.sha256(b"# synthetic fixture a\n").hexdigest(),
            "tools/z.md": hashlib.sha256(b"# synthetic fixture z\n").hexdigest(),
        })

    def test_assembled_probes_and_compiled_scripts_need_implementation_authority(self) -> None:
        """A path-rule class never covers source the build assembles or compiles.

        FAILING_BEFORE: ``tests/fixtures/*.S`` (PSP probe assembly the fixture Makefiles
        build and run), Java/Kotlin, shaders, the installer script and the Windows
        resource script needed no exact record, so their bytes could change under the
        ``synthetic_fixture`` or a deterministic class with no trusted record.
        """
        for path in (
            "tests/fixtures/psp_oracle/mutex_imports.S",
            "tests/fixtures/probe/payload.s",
            "tests/fixtures/probe/payload.asm",
            "android/app/src/main/java/example/Main.java",
            "android/app/src/main/kotlin/example/Main.kt",
            "android/app/build.gradle.kts",
            "shaders/blit.hlsl",
            "shaders/blit.glsl",
            "assets/installer/nakagawa.iss",
            "assets/brand/nakagawa.rc",
        ):
            with self.subTest(path=path):
                self.assertTrue(provenance_ledger._admission_requires_implementation(path))
        for path in ("tests/fixtures/probe/expected.json", "docs/guide.md", "README.md"):
            with self.subTest(path=path):
                self.assertFalse(provenance_ledger._admission_requires_implementation(path))

    # -- validation ----------------------------------------------------------

    def test_validate_ledger_rejects_stale_or_missing_hashes(self) -> None:
        document = {"entries": [
            {"path": "src/a.c", "classification": "project_authored_attested",
             "evidence": {"source": "x"}, "sha256": "too-short"},
            {"path": "src/b.c", "classification": "project_authored_attested",
             "evidence": {"source": "x"}},
        ]}
        errors = provenance_ledger.validate_ledger(document)
        hash_errors = [e for e in errors if "content hash" in e]
        self.assertEqual(len(hash_errors), 2)

    def test_claims_ledger_drops_only_the_hashes(self) -> None:
        """The claims-only committed form (#1673) keeps every claim and nothing else changes."""
        hashed: dict[str, Any] = {
            "schema_version": 1, "generated_by": "tools/provenance_ledger.py", "entries": [
            {"path": "src/a.c", "classification": "project_authored_attested",
             "evidence": {"record_id": "r"}, "sha256": "a" * 64},
            {"path": "PUBLIC_EXPORT.json", "classification": "reviewed_configuration",
             "evidence": {"source": "x"}},
            ],
        }
        claims = provenance_ledger.claims_ledger(hashed)
        self.assertEqual(claims["schema_version"], provenance_ledger.CLAIMS_LEDGER_SCHEMA_VERSION)
        self.assertEqual(claims["generated_by"], hashed["generated_by"])
        self.assertEqual(claims["entries"], [
            {"path": "src/a.c", "classification": "project_authored_attested",
             "evidence": {"record_id": "r"}},
            {"path": "PUBLIC_EXPORT.json", "classification": "reviewed_configuration",
             "evidence": {"source": "x"}},
        ])
        self.assertEqual(hashed["entries"][0]["sha256"], "a" * 64, "the input is not mutated")
        self.assertTrue(provenance_ledger.is_claims_ledger(claims))
        self.assertFalse(provenance_ledger.is_claims_ledger(hashed))
        self.assertEqual(provenance_ledger.validate_ledger(claims, require_resolved=True), [])

    def test_validate_ledger_refuses_a_half_converted_claims_ledger(self) -> None:
        document = {"schema_version": provenance_ledger.CLAIMS_LEDGER_SCHEMA_VERSION, "entries": [
            {"path": "src/a.c", "classification": "project_authored_attested",
             "evidence": {"source": "x"}, "sha256": "a" * 64},
            {"path": "src/b.c", "classification": "project_authored_attested",
             "evidence": {"source": "x"}},
        ]}
        self.assertEqual(provenance_ledger.validate_ledger(document),
                         ["claims ledger carries a content hash for src/a.c"])

    def test_validate_ledger_rejects_unknown_classification(self) -> None:
        document = {"entries": [
            {"path": "src/a.c", "classification": "project-authored-independent",
             "evidence": {"source": "x"}, "sha256": "0" * 64},
        ]}
        errors = provenance_ledger.validate_ledger(document)
        self.assertTrue(any("unsupported provenance class" in e for e in errors))

    def test_validate_ledger_require_resolved_rejects_unresolved(self) -> None:
        document = {"entries": [
            {"path": "src/a.c", "classification": "unresolved",
             "evidence": {"source": "missing path-specific provenance record"}, "sha256": "0" * 64},
        ]}
        self.assertTrue(any(
            "unresolved" in e
            for e in provenance_ledger.validate_ledger(document, require_resolved=True)
        ))
        self.assertFalse(any(
            "unresolved" in e for e in provenance_ledger.validate_ledger(document)
        ))

    def test_check_mode_rejects_unresolved_ledger_via_cli(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            ledger = Path(temp_dir) / "public_provenance_ledger.json"
            ledger.write_text(json.dumps({"entries": [
                {"path": "src/a.c", "classification": "unresolved",
                 "evidence": {"source": "missing path-specific provenance record"},
                 "sha256": "0" * 64},
            ]}), encoding="utf-8")
            code = provenance_ledger.main(["--check", "--output", str(ledger)])
        self.assertEqual(code, 1)


class _RefreshFixture:
    """Small real Git repository with a trusted baseline ledger."""

    def __init__(self, testcase: unittest.TestCase, excluded: tuple[str, ...] = ()) -> None:
        self.tmp = Path(testcase.enterContext(tempfile.TemporaryDirectory()))
        self.excluded = excluded
        self.repo = self.tmp / "candidate"
        self.repo.mkdir()
        for argv in (("init", "-q", "."),):
            run_git(argv, cwd=self.repo, check=True, capture_output=True)

        self._write("LICENSE", "Synthetic fixture license placeholder\n")
        self._write("NOTICE.md", "# Notices\n\nSynthetic fixture.\n")
        self._write("README.md", "# Synthetic refresh fixture\n")
        self._write("AGENTS.md", "# Synthetic refresh fixture\n")
        self._write("docs/guide.md", "# Guide\n\nSynthetic fixture.\n")
        self._write("src/rt/existing.c", self.source)
        self._write("tools/helper.py", self.helper)
        self._write(self.test_helper, self.test_helper_source)
        self._write(self.route, self.route_source)
        self._write("assets/release_manifest.json", '{"name": "synthetic", "components": []}\n')
        self._write_policy()
        self._write("assets/public_provenance_ledger.json", "")
        self._write("PUBLIC_EXPORT.json", "")
        self._write_ledger()
        self._write_export()
        run_git(["add", "-A"], cwd=self.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "synthetic trusted baseline"], cwd=self.repo,
                check=True, capture_output=True)
        self.baseline = self._git("rev-parse", "HEAD")

        self.trusted_policy = self.tmp / "trusted-policy.json"
        self.trusted_ledger = self.tmp / "trusted-ledger.json"
        self.trusted_manifest = self.tmp / "trusted-manifest.json"
        shutil.copy2(self.repo / "assets/public_source_profile.json", self.trusted_policy)
        shutil.copy2(self.repo / "assets/public_provenance_ledger.json", self.trusted_ledger)
        shutil.copy2(self.repo / "assets/release_manifest.json", self.trusted_manifest)

    def detailed_ledger(
        self, *, wildcard_only: bool = False, approvals: list[dict] | None = None,
        extra_records: list[dict] | None = None,
    ) -> Path:
        """External detailed development ledger matching ``_classification()``.

        Refreshing an implementation class requires this authority, because a
        public snapshot alone cannot show that its implementation entries are
        still backed by exact records.  ``wildcard_only`` models the historical
        public tree, where ``tools/helper.py`` was covered only by the inert
        ``tools/*`` pattern.  ``approvals`` adds optional legacy
        ``reviewed_blobs`` exact-bytes approvals for strict-mode coverage.
        """
        helper = (
            {"id": "tooling-general", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["tools/*"]}
            if wildcard_only else
            {"id": "PROV-HELPER", "classification": "project-authored-independent",
             "evidence_tier": "H", "paths": ["tools/helper.py"]}
        )
        records = [
            helper,
            {"id": "PROV-EXISTING", "classification": "project-authored-independent",
             "evidence_tier": "H", "paths": ["src/rt/existing.c"]},
            {"id": "PROV-ROUTE", "classification": "project-authored-independent",
             "evidence_tier": "H", "paths": [self.route]},
        ]
        if extra_records:
            records.extend(extra_records)
        document: dict = {"records": records}
        if approvals:
            document["reviewed_blobs"] = approvals
        path = self.tmp / ("detailed-wildcard.json" if wildcard_only else "detailed-ledger.json")
        path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        return path

    source = (
        "// SPDX-License-Identifier: GPL-3.0-or-later\n"
        "/* synthetic fixture - not a retail or private input */\n"
        "int existing(void) { return 0; }\n"
    )
    helper = (
        "# SPDX-License-Identifier: GPL-3.0-or-later\n"
        "# synthetic fixture - not a retail or private input\n"
        "def helper():\n    return 0\n"
    )
    test_helper = "tools/test_recordless.py"
    test_helper_source = (
        "# SPDX-License-Identifier: GPL-3.0-or-later\n"
        "# synthetic fixture - not a retail or private input\n"
        "def test_helper():\n    return 0\n"
    )
    route = "src/routes/[id]/export/route.ts"
    route_source = (
        "// SPDX-License-Identifier: GPL-3.0-or-later\n"
        "// synthetic fixture - literal bracketed route path\n"
        "export function route(): number { return 0; }\n"
    )

    def _write(self, relative: str, content: str | bytes) -> None:
        path = self.repo / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, str):
            path.write_text(content, encoding="utf-8", newline="\n")
        else:
            path.write_bytes(content)

    def _git(self, *argv: str) -> str:
        return cast(
            str,
            run_git(argv, cwd=self.repo, check=True, capture_output=True, text=True).stdout.strip(),
        )

    #: Phantom include that mirrors the real repository: listed in
    #: ``include_paths`` but never tracked, so removing it is an exact bounded
    #: policy delta that changes no tree path's disposition.
    PHANTOM_INCLUDE = "TODO.md"

    def _write_policy(self) -> None:
        included = {
            "LICENSE", "NOTICE.md", "README.md", "AGENTS.md", "docs/guide.md",
            "src/rt/existing.c", "tools/helper.py", self.test_helper, self.route,
            "assets/release_manifest.json",
            "assets/public_source_profile.json", "assets/public_provenance_ledger.json",
            "PUBLIC_EXPORT.json", self.PHANTOM_INCLUDE,
        }
        policy = {
            "name": "public-safe-v1",
            "profile_version": "2.0.0",
            "min_tool_version": "0.4.0",
            "build_mode": "PUBLIC_SAFE=1",
            "default_disposition": "REJECT",
            "exclude_prefixes": [],
            "exclude_globs": [],
            "exclude_paths": sorted(self.excluded),
            "include_paths": sorted(included),
        }
        self._write("assets/public_source_profile.json", json.dumps(policy, indent=2) + "\n")

    def _classification(self, relative: str) -> tuple[str, dict]:
        if relative.startswith("docs/") or relative in {"LICENSE", "NOTICE.md", "README.md", "AGENTS.md"}:
            return "reviewed_documentation", {"source": "synthetic publication fixture"}
        if relative.startswith("assets/") or relative == "PUBLIC_EXPORT.json":
            return "reviewed_configuration", {"source": "synthetic publication fixture"}
        if relative == self.test_helper:
            return "synthetic_fixture", {"source": "path-reviewed fixture/test census"}
        record_id = {
            "src/rt/existing.c": "PROV-EXISTING",
            "src/routes/[id]/export/route.ts": "PROV-ROUTE",
        }.get(relative, "PROV-HELPER")
        return "project_authored_attested", {
            "source": "docs/provenance/IMPLEMENTATION_PROVENANCE.json",
            "record_id": record_id,
            "evidence_tier": "H",
            "authorship": "independent implementation record",
            "upstream_attribution": None,
        }

    def _write_ledger(self) -> None:
        entries: list[dict] = []
        for path in sorted(
            relative.relative_to(self.repo).as_posix()
            for relative in self.repo.rglob("*")
            if relative.is_file()
            and ".git" not in relative.relative_to(self.repo).parts
            and relative.relative_to(self.repo).as_posix()
            not in {"assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json"}
        ):
            classification, evidence = self._classification(path)
            entries.append({
                "path": path,
                "classification": classification,
                "evidence": evidence,
                "sha256": hashlib.sha256((self.repo / path).read_bytes()).hexdigest(),
            })
        entries.extend([
            {
                "path": "assets/public_provenance_ledger.json",
                "classification": "reviewed_configuration",
                "evidence": {"source": "synthetic publication fixture"},
            },
            {
                "path": "PUBLIC_EXPORT.json",
                "classification": "generated_from_public_source",
                "evidence": {"source": "synthetic export generator"},
            },
        ])
        document = {"schema_version": 1, "entries": sorted(entries, key=lambda entry: entry["path"])}
        self._write("assets/public_provenance_ledger.json", json.dumps(document, indent=2) + "\n")

    def _write_export(self) -> None:
        files = []
        for relative in sorted(
            path.relative_to(self.repo).as_posix()
            for path in self.repo.rglob("*")
            if path.is_file() and ".git" not in path.relative_to(self.repo).parts
        ):
            raw = b"" if relative == "PUBLIC_EXPORT.json" else (self.repo / relative).read_bytes()
            files.append((relative, raw))
        policy = publication_policy.load_policy(self.repo / "assets" / "public_source_profile.json")
        ledger = (self.repo / "assets" / "public_provenance_ledger.json").read_bytes()
        manifest = (self.repo / "assets" / "release_manifest.json").read_bytes()
        document = build_document(policy, files, provenance_ledger=ledger, manifest=manifest)
        self._write("PUBLIC_EXPORT.json", json.dumps(document, indent=2) + "\n")

    def commit_change(self, relative: str, content: str, message: str) -> None:
        self._write(relative, content)
        run_git(["add", relative], cwd=self.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", message], cwd=self.repo, check=True, capture_output=True)

    def commit_policy_delta(
        self,
        *,
        remove: tuple[str, ...] = (),
        add: tuple[str, ...] = (),
    ) -> bytes:
        """Commit a candidate policy include delta and return its exact bytes.

        Only ``include_paths`` entries are touched; every other policy field is
        preserved byte-for-byte by round-tripping through JSON.
        """
        policy_path = self.repo / "assets/public_source_profile.json"
        policy = json.loads(policy_path.read_text(encoding="utf-8"))
        current = set(policy["include_paths"])
        policy["include_paths"] = sorted((current - set(remove)) | set(add))
        raw = json.dumps(policy, indent=2) + "\n"
        self.commit_change(
            "assets/public_source_profile.json", raw,
            "candidate policy delta",
        )
        return raw.encode("utf-8")

    def external_policy_copy(self, *, baseline: bool = False) -> Path:
        """External byte-for-byte copy of a policy for trusted inputs."""
        source = self.repo / "assets/public_source_profile.json"
        path = self.tmp / ("baseline-policy.json" if baseline else "candidate-policy.json")
        path.write_bytes(source.read_bytes())
        return path

    def policy_delta_authority(
        self,
        *,
        baseline_policy: Path,
        candidate_policy: Path,
        allowed: dict,
        baseline_digest: str | None = None,
        candidate_digest: str | None = None,
        schema_version: int = 1,
    ) -> Path:
        """External policy-delta authority binding both digests and the delta."""
        path = self.tmp / "policy-delta-authority.json"
        path.write_text(json.dumps({
            "schema_version": schema_version,
            "kind": "policy-delta-authority",
            "baseline_policy_sha256": baseline_digest or hashlib.sha256(
                baseline_policy.read_bytes()).hexdigest(),
            "candidate_policy_sha256": candidate_digest or hashlib.sha256(
                candidate_policy.read_bytes()).hexdigest(),
            "allowed_delta": allowed,
        }, indent=2) + "\n", encoding="utf-8")
        return path

    def refresh(
        self,
        *paths: str,
        trusted_ledger: Path | None = None,
        trusted_tree: str | None = None,
        trusted_manifest: Path | None = None,
        trusted_baseline_ledger: Path | None = None,
        trusted_candidate_policy: Path | None = None,
        policy_delta_authority: Path | None = None,
        trusted_policy: Path | None = None,
    ) -> subprocess.CompletedProcess:
        argv = [
            sys.executable, str(REFRESH_TOOL), "refresh-reviewed",
            "--trusted-ledger", str(trusted_ledger or self.trusted_ledger),
            "--candidate-tree", str(self.repo), "--trusted-tree", trusted_tree or self.baseline,
            "--trusted-policy", str(trusted_policy or self.trusted_policy),
            "--trusted-manifest", str(trusted_manifest or self.trusted_manifest), "--paths", *paths,
        ]
        if trusted_candidate_policy is not None or policy_delta_authority is not None:
            delta_argv: list[str] = []
            if trusted_candidate_policy is not None:
                delta_argv += ["--trusted-candidate-policy", str(trusted_candidate_policy)]
            if policy_delta_authority is not None:
                delta_argv += ["--policy-delta-authority", str(policy_delta_authority)]
            argv[argv.index("--paths"):argv.index("--paths")] = delta_argv
        if trusted_baseline_ledger is not None:
            argv[argv.index("--paths"):argv.index("--paths")] = [
                "--trusted-baseline-ledger", str(trusted_baseline_ledger),
            ]
        return subprocess.run(
            argv,
            cwd=ROOT,
            env=isolated_git_env(root=self.repo),
            capture_output=True,
            text=True,
        )

    def _extend_policy(self, *new_paths: str) -> None:
        """Commit a candidate policy that includes exactly the new paths."""
        policy_path = self.repo / "assets" / "public_source_profile.json"
        policy = json.loads(policy_path.read_text(encoding="utf-8"))
        policy["include_paths"] = sorted(set(policy["include_paths"]) | set(new_paths))
        self.commit_change(
            "assets/public_source_profile.json",
            json.dumps(policy, indent=2) + "\n",
            "candidate policy includes admitted path(s)",
        )

    def add_new_path(self, relative: str, content: str, message: str = "candidate new path") -> str:
        """Commit a new tracked path (and its policy include) on the candidate."""
        self._write(relative, content)
        run_git(["add", relative], cwd=self.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", message], cwd=self.repo, check=True, capture_output=True)
        self._extend_policy(relative)
        return hashlib.sha256(content.encode("utf-8")).hexdigest()

    def admission_authority(self, *statements: dict) -> Path:
        """External admission-authority document binding exact paths and digests."""
        path = self.tmp / "admission-authority.json"
        path.write_text(json.dumps({
            "schema_version": 1,
            "kind": "admission-authority",
            "reviewed_new_paths": list(statements),
        }, indent=2) + "\n", encoding="utf-8")
        return path

    def admit(
        self,
        *paths: str,
        authority: Path,
        trusted_ledger: Path | None = None,
        trusted_baseline_ledger: Path | None = None,
        trusted_tree: str | None = None,
        trusted_manifest: Path | None = None,
        trusted_policy: Path | None = None,
        require_reviewed_blobs: bool = False,
    ) -> subprocess.CompletedProcess:
        argv = [
            sys.executable, str(REFRESH_TOOL), "admit-new-reviewed",
            "--trusted-ledger", str(trusted_ledger or self.trusted_ledger),
            "--admission-authority", str(authority),
            "--candidate-tree", str(self.repo), "--trusted-tree", trusted_tree or self.baseline,
            "--trusted-policy", str(trusted_policy or self.trusted_policy),
            "--trusted-manifest", str(trusted_manifest or self.trusted_manifest), "--paths", *paths,
        ]
        if trusted_baseline_ledger is not None:
            argv[argv.index("--paths"):argv.index("--paths")] = [
                "--trusted-baseline-ledger", str(trusted_baseline_ledger),
            ]
        if require_reviewed_blobs:
            argv.insert(argv.index("--paths"), "--require-reviewed-blobs")
        return subprocess.run(
            argv,
            cwd=ROOT,
            env=isolated_git_env(root=self.repo),
            capture_output=True,
            text=True,
        )

    def audit(self, *extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [
                sys.executable, str(AUDIT_TOOL), "--candidate-root", str(self.repo),
                "--candidate-tree", "--public-scope", "--policy", str(self.trusted_policy),
                *extra,
            ],
            cwd=ROOT,
            env=isolated_git_env(root=self.repo),
            capture_output=True,
            text=True,
        )


class ProvenanceRefreshTests(unittest.TestCase):
    def test_existing_attested_path_refreshes_and_audits(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("src/rt/existing.c", fixture.source.replace("return 0", "return 1"), "candidate source edit")
        result = fixture.refresh(
            "src/rt/existing.c",
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

        baseline = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        refreshed = json.loads((fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        old_entries = {entry["path"]: entry for entry in baseline["entries"]}
        new_entries = {entry["path"]: entry for entry in refreshed["entries"]}
        for path, entry in old_entries.items():
            if path != "src/rt/existing.c":
                self.assertEqual(entry, new_entries[path], path)
        self.assertNotEqual(old_entries["src/rt/existing.c"]["sha256"], new_entries["src/rt/existing.c"]["sha256"])
        self.assertEqual(refreshed["refresh"]["candidate_tree"], fixture._git("rev-parse", "HEAD^{tree}"))
        self.assertEqual(refreshed["refresh"]["trusted_tree"], fixture._git("rev-parse", f"{fixture.baseline}^{{tree}}"))
        self.assertEqual(refreshed["refresh"]["refreshed_paths"], ["src/rt/existing.c"])

        export = json.loads((fixture.repo / "PUBLIC_EXPORT.json").read_text(encoding="utf-8"))
        # The candidate tree and the ledger digest are recomputed at
        # verification time; committing either would put one more line in the
        # every-merge-rewrites-it category. The refresh block in the ledger
        # still names the tree it attested, and the audit below re-derives the
        # ledger digest from the exact bytes.
        assert_committed_control(self, export)
        self.assertNotIn("candidate_tree", export)

        self.assertEqual(fixture.audit("--provenance-self-consistency").returncode, 0)
        trusted_refreshed = fixture.tmp / "trusted-refreshed.json"
        shutil.copy2(fixture.repo / "assets/public_provenance_ledger.json", trusted_refreshed)
        audited = fixture.audit("--provenance-ledger", str(trusted_refreshed),
                                "--trusted-manifest", str(fixture.trusted_manifest))
        self.assertEqual(audited.returncode, 0, audited.stderr)

    def test_missing_trusted_ledger_fails_before_writing(self) -> None:
        fixture = _RefreshFixture(self)
        before = (fixture.repo / "assets/public_provenance_ledger.json").read_bytes()
        result = fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.tmp / "missing.json")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_MISSING", result.stderr)
        self.assertEqual(before, (fixture.repo / "assets/public_provenance_ledger.json").read_bytes())

    def test_candidate_ledger_cannot_be_used_as_trusted_input(self) -> None:
        fixture = _RefreshFixture(self)
        result = fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.repo / "assets" / "public_provenance_ledger.json")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_CANDIDATE_CONTROLLED", result.stderr)

    def test_candidate_ledger_edit_cannot_self_authorize_unresolved_path(self) -> None:
        """A candidate ledger edit cannot turn an unresolved path into attested evidence."""
        fixture = _RefreshFixture(self)
        trusted = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        for entry in trusted["entries"]:
            if entry["path"] == "src/rt/existing.c":
                entry["classification"] = "unresolved"
        fixture.trusted_ledger.write_text(json.dumps(trusted, indent=2) + "\n", encoding="utf-8")

        candidate = json.loads((fixture.repo / "assets" / "public_provenance_ledger.json").read_text(encoding="utf-8"))
        for entry in candidate["entries"]:
            if entry["path"] == "src/rt/existing.c":
                entry["classification"] = "project_authored_attested"
                entry["evidence"] = {"source": "candidate self-authorization"}
        fixture.commit_change(
            "assets/public_provenance_ledger.json",
            json.dumps(candidate, indent=2) + "\n",
            "candidate ledger self-authorization attempt",
        )
        result = fixture.refresh(
            "src/rt/existing.c",
            trusted_ledger=fixture.repo / "assets" / "public_provenance_ledger.json",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_CANDIDATE_CONTROLLED", result.stderr)

    def test_a_symlink_blob_stops_the_refresh_as_the_hosted_reader_does(self) -> None:
        """Failing-before (#3658): the refresh tree reader checked only the object kind, so a
        mode-120000 blob (a symlink, whose content is its target) was read as a file, while
        provenance_attest_verify refuses the same tree.  Both now require 100644 or 100755."""
        import provenance_attest_verify as verifier

        fixture = _RefreshFixture(self)

        def git_input(text: str, *argv: str) -> str:
            # Bytes on stdin: text mode would turn each \n into \r\n on Windows, and
            # mktree would keep the \r in every path name.
            out = run_git(argv, cwd=fixture.repo, input=text.encode("utf-8"), check=True,
                          capture_output=True).stdout
            return cast(bytes, out).decode("utf-8").strip()

        target = git_input("guide-target.md", "hash-object", "-w", "--stdin")
        docs = fixture._git("ls-tree", f"{fixture.baseline}:docs").splitlines()
        self.assertEqual(len(docs), 1, docs)
        self.assertTrue(docs[0].startswith("100644 blob ") and docs[0].endswith("\tguide.md"), docs)
        docs_tree = git_input(f"120000 blob {target}\tguide.md\n", "mktree")
        root = [
            f"040000 tree {docs_tree}\tdocs" if line.endswith("\tdocs") else line
            for line in fixture._git("ls-tree", fixture.baseline).splitlines()
        ]
        tree = git_input("\n".join(root) + "\n", "mktree")
        self.assertIn(f"120000 blob {target}\tdocs/guide.md",
                      fixture._git("ls-tree", "-r", tree).splitlines())

        # The hosted reader already refuses this tree.
        with self.assertRaises(verifier.VerifyError) as hosted:
            verifier.read_tree(fixture.repo, tree)
        self.assertEqual(hosted.exception.code, "TREE_INVALID")

        ledger_out = fixture.tmp / "out" / "ledger.json"
        export_out = fixture.tmp / "out" / "export.json"
        result = subprocess.run(
            [
                sys.executable, str(REFRESH_TOOL), "refresh-reviewed",
                "--trusted-ledger", str(fixture.trusted_ledger),
                "--candidate-tree", str(fixture.repo), "--trusted-tree", tree,
                "--trusted-policy", str(fixture.trusted_policy),
                "--trusted-manifest", str(fixture.trusted_manifest),
                "--output", str(ledger_out), "--export-output", str(export_out),
                "--paths", "src/rt/existing.c",
            ],
            cwd=fixture.repo, env=isolated_git_env(root=fixture.repo),
            capture_output=True, text=True,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("TRUSTED_TREE_INVALID", result.stderr)
        self.assertIn("regular file", result.stderr)
        self.assertFalse(ledger_out.exists())
        self.assertFalse(export_out.exists())

        # Control: the fixture's own regular-file trees still pass this reader.
        self.assertIn("docs/guide.md", provenance_ledger._tree_blobs(
            fixture.repo, fixture._git("rev-parse", f"{fixture.baseline}^{{tree}}")))
        executable = git_input("#!/bin/sh\n", "hash-object", "-w", "--stdin")
        regular = fixture._git("ls-tree", fixture.baseline).splitlines()
        mixed = git_input("\n".join([*regular, f"100755 blob {executable}\trun.sh"]) + "\n", "mktree")
        self.assertIn("run.sh", provenance_ledger._tree_blobs(fixture.repo, mixed))

    def test_candidate_tree_cannot_be_used_as_trusted_tree(self) -> None:
        fixture = _RefreshFixture(self)
        result = fixture.refresh("src/rt/existing.c", trusted_tree=str(fixture.repo))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_TREE_CANDIDATE_CONTROLLED", result.stderr)

    def test_trusted_manifest_must_match_trusted_tree(self) -> None:
        fixture = _RefreshFixture(self)
        forged = fixture.tmp / "forged-manifest.json"
        forged.write_text('{"name": "forged", "components": []}\n', encoding="utf-8")
        result = fixture.refresh("src/rt/existing.c", trusted_manifest=forged)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_MANIFEST_MISMATCH", result.stderr)

    def test_candidate_policy_substitution_fails(self) -> None:
        fixture = _RefreshFixture(self)
        policy = (fixture.repo / "assets/public_source_profile.json").read_text(encoding="utf-8")
        fixture.commit_change("assets/public_source_profile.json", policy.replace('"build_mode": "PUBLIC_SAFE=1"', '"build_mode": "PUBLIC_SAFE=forged"'), "candidate policy substitution")
        result = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_POLICY_MISMATCH", result.stderr)

    def test_wildcard_and_directory_authorization_fail(self) -> None:
        for path in ("src/*", "src/rt/"):
            with self.subTest(path=path):
                fixture = _RefreshFixture(self)
                result = fixture.refresh(path)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("REFRESH_PATH_NOT_EXACT", result.stderr)

    def test_literal_bracket_path_is_exact(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change(
            fixture.route,
            fixture.route_source.replace("return 0", "return 1"),
            "candidate literal bracketed route edit",
        )
        result = fixture.refresh(
            fixture.route,
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_new_implementation_path_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("src/rt/new_widget.c", fixture.source, "candidate new implementation")
        result = fixture.refresh("src/rt/new_widget.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("NEW_PATH_REFUSED", result.stderr)

    def test_unrequested_candidate_change_is_stale(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Changed guide\n", "candidate unrelated edit")
        result = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_TREE_STALE", result.stderr)

    def test_dirty_candidate_has_no_tree_identity(self) -> None:
        fixture = _RefreshFixture(self)
        fixture._write("src/rt/existing.c", fixture.source.replace("return 0", "return 2"))
        result = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_TREE_DIRTY", result.stderr)

    def test_unqualified_classification_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        document = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        for entry in document["entries"]:
            if entry["path"] == "src/rt/existing.c":
                entry["classification"] = "reviewed_configuration"
        fixture.trusted_ledger.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        result = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_PATH_UNQUALIFIED", result.stderr)

    def test_trusted_snapshot_must_cover_exact_tree(self) -> None:
        fixture = _RefreshFixture(self)
        document = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        document["entries"] = [entry for entry in document["entries"] if entry["path"] != "src/rt/existing.c"]
        fixture.trusted_ledger.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        result = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_LEDGER_COVERAGE", result.stderr)

    def test_private_boundary_is_rejected(self) -> None:
        fixture = _RefreshFixture(self)
        document = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        document["entries"].append({
            "path": "private/secret.txt", "classification": "project_authored_attested",
            "evidence": {"source": "synthetic private input"}, "sha256": hashlib.sha256(b"private").hexdigest(),
        })
        fixture.trusted_ledger.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        result = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_LEDGER_COVERAGE", result.stderr)

    def test_external_detailed_ledger_requires_an_exact_record(self) -> None:
        fixture = _RefreshFixture(self)
        detailed = fixture.tmp / "trusted-detailed.json"
        detailed.write_text(json.dumps({
            "schema_version": 1,
            "records": [
                {"id": "PROV-EXISTING", "classification": "project-authored-independent", "evidence_tier": "H", "paths": ["src/rt/existing.c"]},
                {"id": "PROV-HELPER", "classification": "project-authored-independent", "evidence_tier": "H", "paths": ["tools/helper.py"]},
                {"id": "PROV-ROUTE", "classification": "project-authored-independent", "evidence_tier": "H", "paths": [fixture.route]},
            ],
        }, indent=2) + "\n", encoding="utf-8")
        fixture.commit_change("src/rt/existing.c", fixture.source.replace("return 0", "return 3"), "candidate source edit")
        result = fixture.refresh("src/rt/existing.c", trusted_ledger=detailed)
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads((fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        entry = next(entry for entry in refreshed["entries"] if entry["path"] == "src/rt/existing.c")
        self.assertEqual(entry["evidence"]["record_id"], "PROV-EXISTING")

    def test_detailed_ledger_refresh_projects_external_evidence_over_baseline(self) -> None:
        fixture = _RefreshFixture(self)
        detailed = fixture.tmp / "trusted-detailed.json"
        detailed.write_text(json.dumps({
            "schema_version": 1,
            "records": [
                {"id": "PROV-EXISTING", "classification": "project-authored-independent", "evidence_tier": "H", "paths": ["src/rt/existing.c"]},
                {"id": "PROV-HELPER", "classification": "project-authored-independent", "evidence_tier": "H", "paths": ["tools/helper.py"]},
                {"id": "PROV-ROUTE", "classification": "project-authored-independent", "evidence_tier": "H", "paths": [fixture.route]},
            ],
        }, indent=2) + "\n", encoding="utf-8")
        fixture.commit_change("src/rt/existing.c", fixture.source.replace("return 0", "return 4"), "candidate source edit")
        result = fixture.refresh(
            "src/rt/existing.c",
            trusted_ledger=detailed,
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads((fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        entry = next(entry for entry in refreshed["entries"] if entry["path"] == "src/rt/existing.c")
        self.assertEqual(entry["evidence"], {
            "source": "docs/provenance/IMPLEMENTATION_PROVENANCE.json",
            "record_id": "PROV-EXISTING",
            "evidence_tier": "H",
            "authorship": "project-authored-independent record",
            "upstream_attribution": None,
        })

    def test_classification_guard_is_load_bearing_mutation(self) -> None:
        """A mutant that removes the class gate must be killed by this test."""
        fixture = _RefreshFixture(self)
        document = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        for entry in document["entries"]:
            if entry["path"] == "src/rt/existing.c":
                entry["classification"] = "reviewed_configuration"
        fixture.trusted_ledger.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        original = fixture.refresh("src/rt/existing.c")
        self.assertNotEqual(original.returncode, 0)
        self.assertIn("TRUSTED_PATH_UNQUALIFIED", original.stderr)

        mutant_root = fixture.tmp / "mutant-tools"
        (mutant_root / "tools").mkdir(parents=True)
        mutant_source = REFRESH_TOOL.read_text(encoding="utf-8")
        needle = "if classification in REFRESHABLE_CLASSES:"
        self.assertIn(needle, mutant_source)
        mutant_source = mutant_source.replace(needle, "if True:  # mutation removes the class gate", 1)
        (mutant_root / "tools" / "provenance_ledger.py").write_text(mutant_source, encoding="utf-8")
        shutil.copy2(ROOT / "tools" / "public_export.py", mutant_root / "tools" / "public_export.py")
        shutil.copy2(ROOT / "tools" / "publication_policy.py", mutant_root / "tools" / "publication_policy.py")
        (mutant_root / "tools" / "nk_core").mkdir()
        shutil.copy2(
            ROOT / "tools" / "nk_core" / "git_isolation.py",
            mutant_root / "tools" / "nk_core" / "git_isolation.py",
        )
        mutant = subprocess.run(
            [
                sys.executable, str(mutant_root / "tools" / "provenance_ledger.py"), "refresh-reviewed",
                "--trusted-ledger", str(fixture.trusted_ledger), "--candidate-tree", str(fixture.repo),
                "--trusted-tree", fixture.baseline, "--trusted-policy", str(fixture.trusted_policy),
                "--trusted-manifest", str(fixture.trusted_manifest), "--paths", "src/rt/existing.c",
            ], cwd=ROOT, env=isolated_git_env(root=fixture.repo), capture_output=True, text=True,
        )
        self.assertEqual(mutant.returncode, 0, mutant.stderr)

    def test_existing_documentation_path_refreshes_without_private_record(self) -> None:
        fixture = _RefreshFixture(self)
        baseline = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        fixture.commit_change("docs/guide.md", "# Changed guide\n", "candidate documentation edit")
        result = fixture.refresh("docs/guide.md")
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads((fixture.repo / "assets" / "public_provenance_ledger.json").read_text(encoding="utf-8"))
        old_entries = {entry["path"]: entry for entry in baseline["entries"]}
        new_entries = {entry["path"]: entry for entry in refreshed["entries"]}
        self.assertEqual(new_entries["docs/guide.md"]["classification"], "reviewed_documentation")
        self.assertNotEqual(old_entries["docs/guide.md"]["sha256"], new_entries["docs/guide.md"]["sha256"])
        self.assertEqual(fixture.audit("--provenance-self-consistency").returncode, 0)

    def test_unchanged_recordless_test_helper_keeps_deterministic_status(self) -> None:
        fixture = _RefreshFixture(self)
        baseline = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        fixture.commit_change("docs/guide.md", "# Changed guide\n", "candidate documentation edit")

        result = fixture.refresh(
            "docs/guide.md", trusted_ledger=fixture.detailed_ledger(),
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        baseline_entry = next(
            entry for entry in baseline["entries"] if entry["path"] == fixture.test_helper
        )
        refreshed_entry = next(
            entry for entry in json.loads(
                (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8")
            )["entries"] if entry["path"] == fixture.test_helper
        )
        self.assertEqual(refreshed_entry["classification"], "synthetic_fixture")
        self.assertEqual(refreshed_entry["sha256"], baseline_entry["sha256"])

    def test_changed_recordless_test_helper_requires_exact_record_before_outputs(self) -> None:
        fixture = _RefreshFixture(self)
        ledger_output = fixture.repo / "assets/public_provenance_ledger.json"
        export_output = fixture.repo / "PUBLIC_EXPORT.json"
        before = (ledger_output.read_bytes(), export_output.read_bytes())
        fixture.commit_change(
            fixture.test_helper,
            fixture.test_helper_source.replace("return 0", "return 1"),
            "candidate test helper edit",
        )

        rejected = fixture.refresh(
            fixture.test_helper,
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
        )

        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("TRUSTED_PATH_MISSING", rejected.stderr)
        self.assertEqual(
            before,
            (ledger_output.read_bytes(), export_output.read_bytes()),
        )

        accepted = fixture.refresh(
            fixture.test_helper,
            trusted_ledger=fixture.detailed_ledger(extra_records=[{
                "id": "PROV-TEST-HELPER",
                "classification": "project-authored-independent",
                "evidence_tier": "H",
                "paths": [fixture.test_helper],
            }]),
            trusted_baseline_ledger=fixture.trusted_ledger,
        )

        self.assertEqual(accepted.returncode, 0, accepted.stderr)
        entry = next(
            entry for entry in json.loads(ledger_output.read_text(encoding="utf-8"))["entries"]
            if entry["path"] == fixture.test_helper
        )
        self.assertEqual(entry["classification"], "project_authored_attested")
        self.assertEqual(entry["evidence"]["record_id"], "PROV-TEST-HELPER")

    def test_staged_generated_controls_are_replaced_not_trusted(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("src/rt/existing.c", fixture.source.replace("return 0", "return 5"), "candidate source edit")
        fixture.commit_change("assets/public_provenance_ledger.json", "{\"candidate\": true}\n", "candidate ledger output edit")
        fixture.commit_change("PUBLIC_EXPORT.json", "{\"candidate\": true}\n", "candidate export output edit")
        result = fixture.refresh(
            "src/rt/existing.c",
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads((fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertIn("entries", refreshed)
        exported = json.loads((fixture.repo / "PUBLIC_EXPORT.json").read_text(encoding="utf-8"))
        assert_committed_control(self, exported)


class TrustedAdmissionTests(unittest.TestCase):
    """``admit-new-reviewed``: initial trusted authority for genuinely new paths.

    The candidate that introduces a new file must not be the source of the
    authority that admits it.  Every admission below therefore runs against an
    external admission-authority document naming exact path + exact digest, an
    external trusted policy, and an external trusted ledger, and refuses every
    softer substitute.
    """

    NEW_DOC = "docs/research/competitive/gap_snapshot.md"

    def _doc_statement(self, path: str, digest: str, **extra: object) -> dict:
        return {
            "path": path,
            "sha256": digest,
            "classification": "reviewed_documentation",
            "origin": "synthetic fixture documentation; independent review of public sources",
            **extra,
        }

    def _commit_outputs(self, fixture: _RefreshFixture) -> str:
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "provenance: admit public metadata"],
                       cwd=fixture.repo, check=True, capture_output=True)
        return fixture._git("rev-parse", "HEAD")

    def _post_admit_audit(self, fixture: _RefreshFixture) -> None:
        # The candidate policy is now the extended policy; audit against it.
        shutil.copy2(
            fixture.repo / "assets/public_source_profile.json", fixture.trusted_policy)
        shutil.copy2(
            fixture.repo / "assets/public_provenance_ledger.json", fixture.trusted_ledger)

    def _entry(self, fixture: _RefreshFixture, path: str) -> dict:
        document = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        entry: dict = next(item for item in document["entries"] if item["path"] == path)
        return entry

    # -- positive: deterministic documentation ------------------------------
    def test_new_documentation_path_is_admitted_from_authority_alone(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Research snapshot\n\nSynthetic fixture.\n")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        baseline_entries = len(json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))["entries"])

        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertEqual(result.returncode, 0, result.stderr)

        entry = self._entry(fixture, self.NEW_DOC)
        self.assertEqual(entry["classification"], "reviewed_documentation")
        self.assertEqual(entry["sha256"], digest)
        self.assertNotIn("record_id", entry["evidence"])
        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertEqual(len(refreshed["entries"]), baseline_entries + 1)
        self.assertEqual(refreshed["admission"]["workflow"], "admit-new-reviewed")
        self.assertEqual(refreshed["admission"]["admitted_paths"], [self.NEW_DOC])
        self.assertEqual(refreshed["admission"]["trusted_tree"],
                         fixture._git("rev-parse", f"{fixture.baseline}^{{tree}}"))
        self.assertEqual(len(refreshed["admission"]["authority_sha256"]), 64)
        self.assertNotIn("refresh", refreshed, "admission output must not masquerade as a refresh")

        export = json.loads((fixture.repo / "PUBLIC_EXPORT.json").read_text(encoding="utf-8"))
        assert_committed_control(self, export)
        policy = json.loads((fixture.repo / "assets/public_source_profile.json").read_text(encoding="utf-8"))
        self.assertIn(self.NEW_DOC, policy["include_paths"])

        self._commit_outputs(fixture)
        self._post_admit_audit(fixture)
        audit = fixture.audit("--provenance-self-consistency")
        self.assertEqual(audit.returncode, 0, audit.stderr)

    def test_multiple_new_docs_admitted_in_one_exact_batch(self) -> None:
        fixture = _RefreshFixture(self)
        second = "docs/research/competitive/action_register.md"
        digest_a = fixture.add_new_path(self.NEW_DOC, "# Snapshot A\n")
        digest_b = fixture.add_new_path(second, "# Register B\n")
        authority = fixture.admission_authority(
            self._doc_statement(self.NEW_DOC, digest_a),
            self._doc_statement(second, digest_b),
        )
        result = fixture.admit(self.NEW_DOC, second, authority=authority)
        self.assertEqual(result.returncode, 0, result.stderr)
        entries = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        paths = {entry["path"] for entry in entries["entries"]}
        self.assertIn(self.NEW_DOC, paths)
        self.assertIn(second, paths)

    def test_new_synthetic_data_fixture_is_admitted_deterministically(self) -> None:
        """Non-executable synthetic data under ``tests/fixtures/`` may use the
        deterministic fixture class from an independent path+hash review."""
        fixture = _RefreshFixture(self)
        new_fixture = "tests/fixtures/admission/sample.json"
        content = '{"synthetic": true}\n'
        digest = fixture.add_new_path(new_fixture, content)
        authority = fixture.admission_authority({
            "path": new_fixture, "sha256": digest,
            "classification": "synthetic_fixture",
            "origin": "explicitly synthetic data fixture",
        })
        result = fixture.admit(new_fixture, authority=authority)
        self.assertEqual(result.returncode, 0, result.stderr)
        entry = self._entry(fixture, new_fixture)
        self.assertEqual(entry["classification"], "synthetic_fixture")
        self.assertNotIn("record_id", entry["evidence"])

    def test_executable_test_cannot_be_admitted_as_a_fixture(self) -> None:
        """Classifier-escape mutant: an executable test under ``tools/`` must not
        reach a deterministic ``synthetic_fixture`` class from its filename."""
        fixture = _RefreshFixture(self)
        new_test = "tools/test_admission_fixture.py"
        content = (
            "# SPDX-License-Identifier: GPL-3.0-or-later\n"
            "# synthetic fixture - no retail or private input\n"
            "def nothing():\n    return 0\n"
        )
        digest = fixture.add_new_path(new_test, content)
        authority = fixture.admission_authority({
            "path": new_test, "sha256": digest,
            "classification": "synthetic_fixture",
            "origin": "explicitly synthetic source-owned fixture",
        })
        result = fixture.admit(new_test, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_CLASS_ESCAPE", result.stderr)
        document = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertNotIn(new_test, {entry["path"] for entry in document["entries"]})

    def test_ci_workflow_and_build_surfaces_require_implementation_authority(self) -> None:
        """Security-sensitive CI/build/config surfaces cannot ride deterministic
        configuration or fixture classes even though their names look like
        configuration."""
        for new_path, content in (
            (".github/workflows/hardened.yml", "name: synthetic\non: push\njobs: {}\n"),
            (".github/actions/hardened/action.yml", "name: synthetic\nruns: {}\n"),
            ("Makefile", "all:\n\t@echo hi\n"),
            ("mk/hardened.mk", "synthetic: ;\n"),
            ("scripts/run.cmd", "@echo off\n"),
            ("docs/run_me.py", "# executable smuggled under docs\n"),
            ("tests/fixtures/gen.sh", "#!/bin/sh\n"),
        ):
            with self.subTest(path=new_path):
                fixture = _RefreshFixture(self)
                digest = fixture.add_new_path(new_path, content)
                classification = (
                    "reviewed_configuration"
                    if new_path.startswith((".github/", "mk/", "Makefile"))
                    or new_path.endswith((".yml", ".yaml"))
                    else "synthetic_fixture"
                )
                authority = fixture.admission_authority({
                    "path": new_path, "sha256": digest,
                    "classification": classification,
                    "origin": "synthetic fixture",
                })
                result = fixture.admit(new_path, authority=authority)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("ADMISSION_CLASS_ESCAPE", result.stderr)

    # -- positive: implementation with stronger external evidence -----------
    def test_new_implementation_path_requires_an_exact_record(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_module.c"
        content = (
            "// SPDX-License-Identifier: GPL-3.0-or-later\n"
            "// synthetic fixture - independent implementation\n"
            "int new_module(void) { return 0; }\n"
        )
        digest = fixture.add_new_path(new_src, content)
        record = {"id": "PROV-NEWMODULE", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": [new_src]}
        detailed = fixture.detailed_ledger(
            extra_records=[record],
            approvals=[{"path": new_src, "sha256": digest,
                        "classification": "project-authored-independent",
                        "record_id": "PROV-NEWMODULE"}],
        )
        authority = fixture.admission_authority({
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch",
            "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation authored from scratch; no upstream bytes",
            "record_id": "PROV-NEWMODULE",
        })
        result = fixture.admit(
            new_src, authority=authority, trusted_ledger=detailed,
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        entry = self._entry(fixture, new_src)
        self.assertEqual(entry["classification"], "project_authored_attested")
        self.assertEqual(entry["evidence"]["record_id"], "PROV-NEWMODULE")
        self.assertEqual(entry["sha256"], digest)

        self._commit_outputs(fixture)
        self._post_admit_audit(fixture)
        self.assertEqual(fixture.audit("--provenance-self-consistency").returncode, 0)

    # -- negative: path discipline -----------------------------------------
    def test_existing_path_is_refused_with_refresh_remedy(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Changed guide\n", "edit an existing path")
        digest = hashlib.sha256((fixture.repo / "docs/guide.md").read_bytes()).hexdigest()
        authority = fixture.admission_authority(self._doc_statement("docs/guide.md", digest))
        result = fixture.admit("docs/guide.md", authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_PATH_EXISTING", result.stderr)
        self.assertIn("refresh-reviewed", result.stderr)

    def test_new_path_is_still_refused_by_refresh(self) -> None:
        """A genuinely new path cannot slip through the refresh route."""
        fixture = _RefreshFixture(self)
        fixture._write(self.NEW_DOC, "# Snapshot\n")
        run_git(["add", self.NEW_DOC], cwd=fixture.repo,
                       check=True, capture_output=True)
        run_git(["commit", "-qm", "candidate new path, policy untouched"],
                       cwd=fixture.repo, check=True, capture_output=True)
        result = fixture.refresh(self.NEW_DOC)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(
            any(code in result.stderr for code in ("NEW_PATH_REFUSED", "CANDIDATE_PUBLIC_BOUNDARY")),
            result.stderr,
        )
        self.assertIn("admit-new-reviewed", result.stderr)

    def test_mixed_new_and_existing_batch_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        existing_digest = hashlib.sha256(
            (fixture.repo / "docs/guide.md").read_bytes()).hexdigest()
        authority = fixture.admission_authority(
            self._doc_statement(self.NEW_DOC, digest),
            self._doc_statement("docs/guide.md", existing_digest),
        )
        result = fixture.admit(self.NEW_DOC, "docs/guide.md", authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_PATH_EXISTING", result.stderr)

    def test_wildcard_and_traversal_paths_are_refused(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        for bad in ("docs/*", "docs/research/competitive/", "../outside.md",
                    "docs\\backslash.md", "a/../b.md", "docs//double.md"):
            with self.subTest(path=bad):
                result = fixture.admit(bad, authority=authority)
                self.assertNotEqual(result.returncode, 0, bad)
                self.assertTrue(
                    any(code in result.stderr for code in
                        ("ADMISSION_PATH_NOT_EXACT", "ADMISSION_AUTHORITY_SCOPE",
                         "ADMISSION_AUTHORITY_INVALID", "ADMISSION_PATH_DUPLICATE",
                         "CANDIDATE_PATH_MISSING")),
                    result.stderr)

    def test_duplicate_requested_path_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        result = fixture.admit(self.NEW_DOC, self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_PATH_DUPLICATE", result.stderr)

    def test_nonexistent_candidate_path_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        digest = hashlib.sha256(b"no such bytes").hexdigest()
        authority = fixture.admission_authority(self._doc_statement(
            "docs/research/missing.md", digest))
        result = fixture.admit("docs/research/missing.md", authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_PATH_MISSING", result.stderr)

    def test_excluded_private_class_is_refused(self) -> None:
        private = "docs/private/plan.md"
        fixture = _RefreshFixture(self, excluded=(private,))
        digest = fixture.add_new_path(private, "# Private\n")
        authority = fixture.admission_authority(self._doc_statement(private, digest))
        result = fixture.admit(private, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_PATH_EXCLUDED", result.stderr)

    # -- negative: authority discipline ------------------------------------
    def test_authority_for_path_a_cannot_admit_path_b(self) -> None:
        fixture = _RefreshFixture(self)
        digest_a = fixture.add_new_path(self.NEW_DOC, "# Snapshot A\n")
        other = "docs/research/competitive/other.md"
        fixture.add_new_path(other, "# Snapshot B\n")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest_a))
        result = fixture.admit(other, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_AUTHORITY_SCOPE", result.stderr)

    def test_authority_for_old_bytes_cannot_admit_new_bytes(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.add_new_path(self.NEW_DOC, "# Original bytes\n")
        stale_digest = hashlib.sha256(b"# Old content that no longer exists\n").hexdigest()
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, stale_digest))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_HASH_MISMATCH", result.stderr)

    def test_doc_class_authority_cannot_admit_implementation(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        authority = fixture.admission_authority(self._doc_statement(new_src, digest))
        result = fixture.admit(new_src, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        # The source path is implementation-bearing, so the hardened gate
        # refuses the deterministic class before the derived-class check runs.
        self.assertTrue(
            any(code in result.stderr for code in ("ADMISSION_CLASS_ESCAPE", "ADMISSION_CLASS_MISMATCH")),
            result.stderr,
        )

    def test_record_id_must_bind_the_exact_covering_record(self) -> None:
        """An implementation admission authority that omits or mis-cites the
        covering detailed record must fail closed (Section 11 binding)."""
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": [new_src]}
        detailed = fixture.detailed_ledger(
            extra_records=[record],
            approvals=[{"path": new_src, "sha256": digest,
                        "classification": "project-authored-independent",
                        "record_id": "PROV-NEWWIDGET"}],
        )
        base = {
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation",
        }
        for statement, expected in (
            (dict(base), "ADMISSION_AUTHORITY_RECORD_UNBOUND"),
            (dict(base, record_id="PROV-OTHER"), "ADMISSION_AUTHORITY_RECORD_UNBOUND"),
        ):
            with self.subTest(record_id=statement.get("record_id")):
                authority = fixture.admission_authority(statement)
                result = fixture.admit(
                    new_src, authority=authority, trusted_ledger=detailed,
                    trusted_baseline_ledger=fixture.trusted_ledger,
                    require_reviewed_blobs=True,
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(expected, result.stderr)
        # A deterministic-class admission may not carry a record_id at all.
        doc_fixture = _RefreshFixture(self)
        doc_digest = doc_fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        authority = doc_fixture.admission_authority(self._doc_statement(
            self.NEW_DOC, doc_digest, record_id="PROV-EXISTING"))
        result = doc_fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_AUTHORITY_RECORD_UNBOUND", result.stderr)

    def test_implementation_admission_needs_no_duplicate_blob_approval(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": [new_src]}
        detailed = fixture.detailed_ledger(extra_records=[record])  # record, no approval
        authority = fixture.admission_authority({
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation",
            "record_id": "PROV-NEWWIDGET",
        })
        result = fixture.admit(
            new_src, authority=authority, trusted_ledger=detailed,
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self._entry(fixture, new_src)["sha256"], digest)

        strict_fixture = _RefreshFixture(self)
        strict_digest = strict_fixture.add_new_path(new_src, strict_fixture.source)
        strict_record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                         "evidence_tier": "H", "paths": [new_src]}
        strict_detailed = strict_fixture.detailed_ledger(extra_records=[strict_record])
        strict_authority = strict_fixture.admission_authority({
            "path": new_src, "sha256": strict_digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation",
            "record_id": "PROV-NEWWIDGET",
        })
        strict_result = strict_fixture.admit(
            new_src, authority=strict_authority, trusted_ledger=strict_detailed,
            trusted_baseline_ledger=strict_fixture.trusted_ledger,
            require_reviewed_blobs=True,
        )
        self.assertNotEqual(strict_result.returncode, 0)
        self.assertIn("BLOB_UNAPPROVED", strict_result.stderr)

    def test_implementation_without_exact_record_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        detailed = fixture.detailed_ledger()  # no record for new_src
        authority = fixture.admission_authority({
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation",
        })
        result = fixture.admit(
            new_src, authority=authority, trusted_ledger=detailed,
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_PATH_MISSING", result.stderr)

    def test_implementation_with_snapshot_only_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        authority = fixture.admission_authority({
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation",
        })
        result = fixture.admit(new_src, authority=authority)  # snapshot only
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_RECORD_REQUIRED", result.stderr)

    def test_implementation_without_origin_evidence_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": [new_src]}
        detailed = fixture.detailed_ledger(
            extra_records=[record],
            approvals=[{"path": new_src, "sha256": digest,
                        "classification": "project-authored-independent",
                        "record_id": "PROV-NEWWIDGET"}],
        )
        authority = fixture.admission_authority({
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch",  # no license, no origin text
        })
        result = fixture.admit(
            new_src, authority=authority, trusted_ledger=detailed,
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_AUTHORITY_INCOMPLETE", result.stderr)

    def test_blob_approval_citing_wrong_record_or_class_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": [new_src]}
        for approval, code in (
            ({"path": new_src, "sha256": digest,
              "classification": "project-authored-independent",
              "record_id": "PROV-EXISTING"}, "BLOB_APPROVAL_RECORD_MISMATCH"),
            ({"path": new_src, "sha256": digest,
              "classification": "derived-translated",
              "record_id": "PROV-NEWWIDGET"}, "BLOB_APPROVAL_CLASS_MISMATCH"),
        ):
            with self.subTest(code=code):
                detailed = fixture.detailed_ledger(
                    extra_records=[record], approvals=[approval])
                authority = fixture.admission_authority({
                    "path": new_src, "sha256": digest,
                    "classification": "project_authored_attested",
                    "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
                    "origin": "synthetic fixture implementation",
                    "record_id": "PROV-NEWWIDGET",
                })
                result = fixture.admit(
                    new_src, authority=authority, trusted_ledger=detailed,
                    trusted_baseline_ledger=fixture.trusted_ledger,
                    require_reviewed_blobs=True,
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(code, result.stderr)

    def test_authority_inside_candidate_is_candidate_controlled(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        smuggled = fixture.repo / "docs/research/admission-authority.json"
        smuggled.write_text(json.dumps({
            "schema_version": 1, "kind": "admission-authority",
            "reviewed_new_paths": [self._doc_statement(self.NEW_DOC, digest)],
        }), encoding="utf-8")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "smuggle authority"], cwd=fixture.repo,
                       check=True, capture_output=True)
        result = fixture.admit(self.NEW_DOC, authority=smuggled)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_CANDIDATE_CONTROLLED", result.stderr)

    def test_candidate_ledger_or_policy_cannot_be_trusted_inputs(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        in_tree = fixture.repo / "assets/public_provenance_ledger.json"
        result = fixture.admit(self.NEW_DOC, authority=authority,
                               trusted_ledger=in_tree)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_CANDIDATE_CONTROLLED", result.stderr)
        policy_in_tree = fixture.repo / "assets/public_source_profile.json"
        result = fixture.admit(
            self.NEW_DOC, authority=authority,
            trusted_policy=policy_in_tree)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_CANDIDATE_CONTROLLED", result.stderr)

    # -- negative: tree discipline -----------------------------------------
    def test_candidate_with_extra_unrequested_change_is_stale(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        fixture.commit_change("src/rt/existing.c", fixture.source.replace("return 0", "return 7"),
                              "unrequested existing-path edit")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_TREE_STALE", result.stderr)

    def test_candidate_adding_an_unadmitted_file_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        fixture.add_new_path("docs/research/competitive/unadmitted.md", "# Unadmitted\n")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_TREE_SCOPE", result.stderr)

    def test_candidate_policy_adding_an_unadmitted_include_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        fixture._extend_policy("docs/research/competitive/unadmitted.md")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_POLICY_MISMATCH", result.stderr)

    def test_candidate_forged_controls_are_replaced_not_trusted(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        fixture.commit_change("assets/public_provenance_ledger.json", "{\"candidate\": true}\n",
                              "candidate forged ledger")
        fixture.commit_change("PUBLIC_EXPORT.json", "{\"candidate\": true}\n",
                              "candidate forged export")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertIn("entries", refreshed)
        self.assertIn("admission", refreshed)
        exported = json.loads((fixture.repo / "PUBLIC_EXPORT.json").read_text(encoding="utf-8"))
        assert_committed_control(self, exported)

    def test_stale_trusted_baseline_ledger_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        # The candidate's own policy/ledger state is irrelevant; corrupt the
        # trusted baseline snapshot by dropping a required entry.
        document = json.loads(fixture.trusted_ledger.read_text(encoding="utf-8"))
        document["entries"] = [e for e in document["entries"] if e["path"] != "docs/guide.md"]
        short = fixture.tmp / "short-snapshot.json"
        short.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, digest))
        result = fixture.admit(self.NEW_DOC, authority=authority, trusted_ledger=short)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_LEDGER_COVERAGE", result.stderr)

    def test_authority_digest_must_be_lowercase_full_sha256(self) -> None:
        fixture = _RefreshFixture(self)
        digest = fixture.add_new_path(self.NEW_DOC, "# Snapshot\n")
        authority = fixture.admission_authority(self._doc_statement(
            self.NEW_DOC, digest.upper()))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_AUTHORITY_INVALID", result.stderr)

    # -- load-bearing mutations --------------------------------------------
    def test_bytes_binding_guard_is_load_bearing_mutation(self) -> None:
        """A mutant that drops the authority digest check must be killed."""
        fixture = _RefreshFixture(self)
        fixture.add_new_path(self.NEW_DOC, "# Actual bytes\n")
        other_digest = hashlib.sha256(b"# Completely different bytes\n").hexdigest()
        authority = fixture.admission_authority(self._doc_statement(self.NEW_DOC, other_digest))
        result = fixture.admit(self.NEW_DOC, authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADMISSION_HASH_MISMATCH", result.stderr)

        mutant_root = fixture.tmp / "mutant-bytes"
        (mutant_root / "tools").mkdir(parents=True)
        mutant_source = REFRESH_TOOL.read_text(encoding="utf-8")
        needle = "if statement[\"sha256\"] != candidate_hash:"
        self.assertIn(needle, mutant_source)
        mutant_source = mutant_source.replace(needle, "if False:  # mutation removes the bytes check", 1)
        (mutant_root / "tools" / "provenance_ledger.py").write_text(mutant_source, encoding="utf-8")
        shutil.copy2(ROOT / "tools" / "public_export.py", mutant_root / "tools" / "public_export.py")
        shutil.copy2(ROOT / "tools" / "publication_policy.py", mutant_root / "tools" / "publication_policy.py")
        (mutant_root / "tools" / "nk_core").mkdir()
        shutil.copy2(
            ROOT / "tools" / "nk_core" / "git_isolation.py",
            mutant_root / "tools" / "nk_core" / "git_isolation.py",
        )
        mutant = subprocess.run(
            [
                sys.executable, str(mutant_root / "tools" / "provenance_ledger.py"),
                "admit-new-reviewed",
                "--trusted-ledger", str(fixture.trusted_ledger),
                "--admission-authority", str(authority),
                "--candidate-tree", str(fixture.repo), "--trusted-tree", fixture.baseline,
                "--trusted-policy", str(fixture.trusted_policy),
                "--trusted-manifest", str(fixture.trusted_manifest),
                "--paths", self.NEW_DOC,
            ], cwd=ROOT, env=isolated_git_env(root=fixture.repo), capture_output=True, text=True,
        )
        self.assertEqual(mutant.returncode, 0, mutant.stderr)

    def test_blob_approval_guard_remains_available_as_strict_opt_in(self) -> None:
        """The duplicate blob gate is optional, but strict mode stays tested."""
        fixture = _RefreshFixture(self)
        new_src = "src/rt/new_widget.c"
        digest = fixture.add_new_path(new_src, fixture.source)
        record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                  "evidence_tier": "H", "paths": [new_src]}
        detailed = fixture.detailed_ledger(extra_records=[record])  # record but NO approval
        authority = fixture.admission_authority({
            "path": new_src, "sha256": digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation",
            "record_id": "PROV-NEWWIDGET",
        })
        result = fixture.admit(
            new_src, authority=authority, trusted_ledger=detailed,
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

        strict_fixture = _RefreshFixture(self)
        strict_digest = strict_fixture.add_new_path(new_src, strict_fixture.source)
        strict_record = {"id": "PROV-NEWWIDGET", "classification": "project-authored-independent",
                         "evidence_tier": "H", "paths": [new_src]}
        strict_detailed = strict_fixture.detailed_ledger(extra_records=[strict_record])
        strict_authority = strict_fixture.admission_authority({
            "path": new_src, "sha256": strict_digest,
            "classification": "project_authored_attested",
            "origin_kind": "authored_from_scratch", "license": "GPL-2.0-or-later",
            "origin": "synthetic fixture implementation", "record_id": "PROV-NEWWIDGET",
        })
        strict_result = strict_fixture.admit(
            new_src, authority=strict_authority, trusted_ledger=strict_detailed,
            trusted_baseline_ledger=strict_fixture.trusted_ledger,
            require_reviewed_blobs=True,
        )
        self.assertNotEqual(strict_result.returncode, 0)
        self.assertIn("BLOB_UNAPPROVED", strict_result.stderr)

        mutant_root = fixture.tmp / "mutant-approval"
        (mutant_root / "tools").mkdir(parents=True)
        mutant_source = REFRESH_TOOL.read_text(encoding="utf-8")
        needle = "approval = approvals.get((path, candidate_hash))"
        self.assertIn(needle, mutant_source)
        mutant_source = mutant_source.replace(
            needle,
            "approval = {\"record_id\": \"PROV-NEWWIDGET\", \"classification\": \"project-authored-independent\"}  # mutation invents approval",
            1,
        )
        (mutant_root / "tools" / "provenance_ledger.py").write_text(mutant_source, encoding="utf-8")
        shutil.copy2(ROOT / "tools" / "public_export.py", mutant_root / "tools" / "public_export.py")
        shutil.copy2(ROOT / "tools" / "publication_policy.py", mutant_root / "tools" / "publication_policy.py")
        (mutant_root / "tools" / "nk_core").mkdir()
        shutil.copy2(
            ROOT / "tools" / "nk_core" / "git_isolation.py",
            mutant_root / "tools" / "nk_core" / "git_isolation.py",
        )
        mutant = subprocess.run(
            [
                sys.executable, str(mutant_root / "tools" / "provenance_ledger.py"),
                "admit-new-reviewed",
                "--trusted-ledger", str(strict_detailed),
                "--admission-authority", str(strict_authority),
                "--candidate-tree", str(strict_fixture.repo), "--trusted-tree", strict_fixture.baseline,
                "--trusted-policy", str(strict_fixture.trusted_policy),
                "--trusted-manifest", str(strict_fixture.trusted_manifest),
                "--trusted-baseline-ledger", str(strict_fixture.trusted_ledger),
                "--require-reviewed-blobs",
                "--paths", new_src,
            ], cwd=ROOT, env=isolated_git_env(root=strict_fixture.repo), capture_output=True, text=True,
        )
        self.assertEqual(mutant.returncode, 0, mutant.stderr)


class SelfReferentialEntryTests(unittest.TestCase):
    """The two entries that describe the ledger machinery itself carry no digest.

    The hashed generation (the verifier's output, and the schema-1 form the committed
    ledger had before #1673) records a `sha256` for every path it covers, and two of
    those paths are the ledger and the export document. A file
    cannot contain its own hash, and the two documents also hash each other:
    `PUBLIC_EXPORT.json` records `provenance_ledger_sha256`. Writing a digest for
    either one is therefore not merely stale, it cannot converge -- refreshing one
    invalidates the other, forever.

    `publish_audit` does not enforce these two paths, so a wrong value here is
    invisible to every gate. That is exactly why it needs a test: the honest
    representation is the absent key, and nothing else was going to notice.
    """

    SELF_REFERENTIAL = ("PUBLIC_EXPORT.json", "assets/public_provenance_ledger.json")

    def setUp(self) -> None:
        self.ledger = json.loads(
            (ROOT / "assets" / "public_provenance_ledger.json").read_text(encoding="utf-8")
        )
        self.by_path = {entry["path"]: entry for entry in self.ledger["entries"]}

    def test_self_referential_entries_carry_no_sha256(self) -> None:
        for path in self.SELF_REFERENTIAL:
            with self.subTest(path=path):
                self.assertIn(path, self.by_path, "the entry itself must still exist")
                self.assertNotIn(
                    "sha256",
                    self.by_path[path],
                    f"{path} records a digest of itself, which can never be correct: "
                    "refreshing it changes the bytes being hashed. Omit the key.",
                )

    def test_the_committed_ledger_is_the_claims_form(self) -> None:
        """No entry carries a hash at all (#1673), so the exemption above is now universal.

        The committed ledger holds claims; the hosted attestation regenerates every hash from
        the trusted authority and compares the committed claims with that generation's claims
        form, byte for byte. A half-converted file is refused by ``validate_ledger``.
        """
        self.assertEqual(self.ledger["schema_version"], provenance_ledger.CLAIMS_LEDGER_SCHEMA_VERSION)
        hashed = [entry["path"] for entry in self.ledger["entries"] if "sha256" in entry]
        self.assertEqual(hashed, [])
        self.assertEqual(provenance_ledger.validate_ledger(self.ledger, require_resolved=True), [])

    def test_the_exemption_is_justified_by_the_documents_themselves(self) -> None:
        """Pin the circularity, so the exemption cannot be cargo-culted wider.

        Each of the two paths is either the ledger (which would hash itself) or a
        document the ledger's own bytes depend on.
        """
        export = json.loads((ROOT / "PUBLIC_EXPORT.json").read_text(encoding="utf-8"))
        # The committed control no longer hashes the ledger blob at all, so the
        # circularity exemption is unnecessary rather than merely permitted.
        # What it must still do is exclude itself from its own content digest,
        # and that exclusion is what the recomputation reads.
        self.assertIn("PUBLIC_EXPORT.json", export["digest_excludes"])

        # The generator's control for this tree is the shape the repository
        # commits. The committed file may still carry the tree-derived fields
        # until a maintainer regenerates it -- that is the pending refresh, not
        # a defect -- but nothing else may differ from the control, so the file
        # can only ever be the control plus the fields being removed.
        policy = publication_policy.load_policy(ROOT / "assets/public_source_profile.json")
        files = index_files(ROOT)
        ledger_bytes = (ROOT / "assets" / "public_provenance_ledger.json").read_bytes()
        control = build_control_document(
            build_document(
                policy, files,
                provenance_ledger=ledger_bytes,
                manifest=(ROOT / "assets/release_manifest.json").read_bytes()
                if (ROOT / "assets/release_manifest.json").is_file() else None,
            )
        )
        for field in EXPORT_CONTROL_OMITTED_FIELDS:
            self.assertNotIn(field, control, f"the generated control must omit {field}")
        extra = set(export) - set(control)
        self.assertTrue(
            extra <= set(EXPORT_CONTROL_OMITTED_FIELDS),
            f"the committed export differs from the generated control in "
            f"{sorted(extra)}, which is not a pending-regeneration field",
        )


class BaselineReuseTests(unittest.TestCase):
    """A generated public ledger must be reusable as the next trusted baseline.

    ``refresh-reviewed`` records the candidate tree it read *before* writing the
    regenerated ledger and export, so a shipped ledger's ``refresh`` block can
    never name the tree that then contains it.  Rejecting a snapshot on that
    metadata made every generated baseline permanently unusable while adding no
    authority -- a snapshot is bound to a tree by its entry hashes, which these
    tests exercise directly.
    """

    # -- helpers ---------------------------------------------------------
    def _generation_one(self, fixture: "_RefreshFixture") -> tuple[str, Path]:
        """Refresh once, commit the generated outputs, and export the resulting
        ledger as an external snapshot.  Returns ``(trusted ref, snapshot)``."""
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 1"), "candidate edit")
        result = fixture.refresh(
            "src/rt/existing.c",
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "provenance: refresh public metadata"],
                       cwd=fixture.repo, check=True, capture_output=True)
        trusted_ref = fixture._git("rev-parse", "HEAD")
        snapshot = fixture.tmp / "generation-one.json"
        shutil.copy2(fixture.repo / "assets/public_provenance_ledger.json", snapshot)
        return trusted_ref, snapshot

    def _fails(self, result: subprocess.CompletedProcess, code: str) -> None:
        self.assertNotEqual(result.returncode, 0, "expected a fail-closed refusal")
        self.assertIn(code, result.stderr)

    # -- the round trip the old metadata check made impossible ------------
    def test_generated_snapshot_is_reusable_as_the_next_trusted_baseline(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)

        recorded = json.loads(snapshot.read_text(encoding="utf-8"))["refresh"]
        committed_tree = fixture._git("rev-parse", "HEAD^{tree}")
        self.assertNotEqual(recorded["candidate_tree"], committed_tree,
                            "the recorded candidate tree predates the generated bytes")
        self.assertNotEqual(recorded["trusted_tree"], committed_tree)

        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        result = fixture.refresh(
            "src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
            trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot)
        self.assertEqual(result.returncode, 0, result.stderr)

        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertEqual(
            {entry["path"] for entry in refreshed["entries"]},
            {entry["path"]
             for entry in json.loads(snapshot.read_text(encoding="utf-8"))["entries"]},
        )
        self.assertEqual(refreshed["refresh"]["refreshed_paths"], ["src/rt/existing.c"])

    # -- a snapshot is bound to a tree by content, not by metadata --------
    def test_stale_snapshot_from_another_tree_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, _snapshot = self._generation_one(fixture)
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        # fixture.trusted_ledger is the generation-zero snapshot: correct for the
        # original baseline, stale for the tree now under refresh.
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref,
                            trusted_baseline_ledger=fixture.trusted_ledger),
            "TRUSTED_LEDGER_TREE_MISMATCH")

    def test_snapshot_path_set_must_cover_the_trusted_tree_exactly(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        document = json.loads(snapshot.read_text(encoding="utf-8"))
        document["entries"] = [e for e in document["entries"] if e["path"] != "docs/guide.md"]
        short = fixture.tmp / "short.json"
        short.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=short),
            "TRUSTED_LEDGER_COVERAGE")

    # -- candidate control of any trusted input still fails closed --------
    def test_unrequested_candidate_change_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        fixture.commit_change(
            "tools/helper.py", fixture.helper.replace("return 0", "return 9"), "unrequested")
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot),
            "CANDIDATE_TREE_STALE")

    def test_candidate_edited_ledger_cannot_self_authorize(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        in_tree = fixture.repo / "assets/public_provenance_ledger.json"
        forged = json.loads(in_tree.read_text(encoding="utf-8"))
        for entry in forged["entries"]:
            if entry["path"] == "tools/helper.py":
                entry["classification"] = "upstream_derived"
                entry["evidence"] = {"source": "forged", "record_id": "FORGED"}
        in_tree.write_text(json.dumps(forged, indent=2) + "\n", encoding="utf-8")
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "forge own ledger"], cwd=fixture.repo,
                       check=True, capture_output=True)

        result = fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                                 trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot)
        self.assertEqual(result.returncode, 0, result.stderr)
        produced = {e["path"]: e
                    for e in json.loads(in_tree.read_text(encoding="utf-8"))["entries"]}
        trusted = {e["path"]: e
                   for e in json.loads(snapshot.read_text(encoding="utf-8"))["entries"]}
        self.assertEqual(produced["tools/helper.py"], trusted["tools/helper.py"],
                         "the candidate's own ledger bytes must be discarded, not honoured")
        drifted = [path for path, entry in trusted.items()
                   if path != "src/rt/existing.c" and produced[path] != entry]
        self.assertEqual(drifted, [], "only the requested path may change")

    def test_candidate_substituted_policy_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        policy_path = fixture.repo / "assets/public_source_profile.json"
        policy = json.loads(policy_path.read_text(encoding="utf-8"))
        policy["include_paths"] = sorted(set(policy["include_paths"]) | {"src/rt/evil.c"})
        policy_path.write_text(json.dumps(policy, indent=2) + "\n", encoding="utf-8")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "policy substitution"], cwd=fixture.repo,
                       check=True, capture_output=True)
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot),
            "CANDIDATE_POLICY_MISMATCH")

    def test_candidate_substituted_manifest_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        (fixture.repo / "assets/release_manifest.json").write_text(
            '{"name": "substituted", "components": []}\n', encoding="utf-8")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "manifest substitution"], cwd=fixture.repo,
                       check=True, capture_output=True)
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot),
            "CANDIDATE_TREE_STALE")

    def test_trusted_input_inside_the_candidate_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        smuggled = fixture.repo / "smuggled-baseline.json"
        shutil.copy2(snapshot, smuggled)
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "smuggle trusted input"], cwd=fixture.repo,
                       check=True, capture_output=True)
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=smuggled),
            "TRUSTED_INPUT_CANDIDATE_CONTROLLED")

    # -- a new implementation path is still refused -----------------------
    def test_new_implementation_path_without_a_record_fails_closed(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        fixture._write("src/rt/newthing.c", "int newthing(void) { return 1; }\n")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "new implementation path"], cwd=fixture.repo,
                       check=True, capture_output=True)
        self._fails(
            fixture.refresh("src/rt/newthing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot),
            "NEW_PATH_REFUSED")

    # -- baseline reuse must not resurrect wildcard authority -------------
    def test_wildcard_backed_snapshot_entry_cannot_reattest_new_bytes(self) -> None:
        """The historical public tree carries entries minted by the removed
        ``tools/*`` expansion.  Reusing such a snapshot must not let those
        entries follow a path onto content they never described."""
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        wildcard_only = fixture.detailed_ledger(wildcard_only=True)
        self.assertNotIn(
            "tools/helper.py",
            provenance_ledger._detailed_records(
                json.loads(wildcard_only.read_text(encoding="utf-8"))),
            "the tools/* wildcard must stay inert",
        )
        fixture.commit_change(
            "tools/helper.py", fixture.helper.replace("return 0", "return 9"), "edit helper")
        self._fails(
            fixture.refresh("tools/helper.py", trusted_ledger=wildcard_only,
                            trusted_tree=trusted_ref, trusted_baseline_ledger=snapshot),
            "TRUSTED_PATH_MISSING")

    def test_snapshot_alone_cannot_refresh_an_implementation_path(self) -> None:
        """Without the detailed ledger there is nothing to prove the snapshot's
        implementation class is still backed by an exact record, so the refresh
        must refuse rather than trust the snapshot's own claim."""
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=snapshot,
                            trusted_tree=trusted_ref),
            "TRUSTED_RECORD_REQUIRED")

    # -- deterministic classes keep working from a snapshot alone ---------
    def test_deterministic_paths_still_refresh_from_a_snapshot_alone(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised synthetic fixture.\n",
                              "documentation edit")
        result = fixture.refresh("docs/guide.md", trusted_ledger=snapshot,
                                 trusted_tree=trusted_ref)
        self.assertEqual(result.returncode, 0, result.stderr)
        entries = {e["path"]: e for e in json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8")
        )["entries"]}
        self.assertEqual(entries["docs/guide.md"]["sha256"],
                         hashlib.sha256((fixture.repo / "docs/guide.md").read_bytes()).hexdigest())

    def test_snapshot_cannot_relabel_implementation_as_documentation(self) -> None:
        fixture = _RefreshFixture(self)
        trusted_ref, snapshot = self._generation_one(fixture)
        document = json.loads(snapshot.read_text(encoding="utf-8"))
        for entry in document["entries"]:
            if entry["path"] == "src/rt/existing.c":
                entry["classification"] = "reviewed_documentation"
                entry["evidence"] = {"source": "relabelled"}
        relabelled = fixture.tmp / "relabelled.json"
        relabelled.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 2"), "second edit")
        self._fails(
            fixture.refresh("src/rt/existing.c", trusted_ledger=fixture.detailed_ledger(),
                            trusted_tree=trusted_ref, trusted_baseline_ledger=relabelled),
            "TRUSTED_PATH_UNQUALIFIED")


class PolicyDeltaRefreshTests(unittest.TestCase):
    """``refresh-reviewed`` across an independently blessed policy delta (#158).

    The candidate's publication policy may legitimately differ from the
    baseline only when an external executor blesses the exact candidate policy
    bytes (``--trusted-candidate-policy``) and an external
    ``--policy-delta-authority`` document binds the baseline and candidate
    digests plus the exact allowed semantic delta.  The trusted baseline is
    always validated under the baseline policy; the candidate output under the
    blessed candidate policy.  V1 authorizes include/exclude path-list deltas
    only.
    """

    def _entry(self, fixture: _RefreshFixture, path: str) -> dict:
        document = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        entry: dict = next(item for item in document["entries"] if item["path"] == path)
        return entry

    def _allow(self, **lists: list[Any]) -> dict[str, list[Any]]:
        allowed: dict[str, list[Any]] = {
            "include_added": [], "include_removed": [],
            "exclude_added": [], "exclude_removed": [], "rule_changes": [],
        }
        allowed.update(lists)
        return allowed

    def _commit_outputs(self, fixture: _RefreshFixture) -> None:
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "provenance: refresh with policy delta"],
                       cwd=fixture.repo, check=True, capture_output=True)

    # -- positive ----------------------------------------------------------
    def test_doc_refresh_across_blessed_include_removal(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised synthetic fixture.\n", "doc edit")
        candidate_policy_bytes = fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy,
            candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]),
        )
        baseline_policy = json.loads(fixture.trusted_policy.read_text(encoding="utf-8"))
        self.assertIn(fixture.PHANTOM_INCLUDE, baseline_policy["include_paths"])
        self.assertNotIn(fixture.PHANTOM_INCLUDE, json.loads(candidate_policy_bytes)["include_paths"])

        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed,
            policy_delta_authority=authority,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertEqual(
            self._entry(fixture, "assets/public_source_profile.json")["sha256"],
            hashlib.sha256(candidate_policy_bytes).hexdigest(),
            "the policy ledger entry must track the blessed candidate bytes",
        )
        self.assertEqual(
            refreshed["refresh"]["policy_delta"],
            self._allow(include_removed=[fixture.PHANTOM_INCLUDE]),
        )
        self.assertEqual(
            refreshed["refresh"]["blessed_candidate_policy_sha256"],
            hashlib.sha256(candidate_policy_bytes).hexdigest(),
        )
        self.assertNotIn("admission", refreshed)
        # The export is regenerated from the blessed candidate policy bytes.
        export = json.loads((fixture.repo / "PUBLIC_EXPORT.json").read_text(encoding="utf-8"))
        assert_committed_control(self, export)

        self._commit_outputs(fixture)
        shutil.copy2(fixture.repo / "assets/public_source_profile.json", fixture.trusted_policy)
        shutil.copy2(fixture.repo / "assets/public_provenance_ledger.json", fixture.trusted_ledger)
        self.assertEqual(fixture.audit("--provenance-self-consistency").returncode, 0)

    def test_implementation_refresh_across_blessed_include_removal(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 1"), "source edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy,
            candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]),
        )
        result = fixture.refresh(
            "src/rt/existing.c",
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
            trusted_candidate_policy=blessed,
            policy_delta_authority=authority,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        entry = self._entry(fixture, "src/rt/existing.c")
        self.assertEqual(entry["evidence"]["record_id"], "PROV-EXISTING")
        self.assertEqual(refreshed["refresh"]["policy_delta"],
                         self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))

    def test_multiple_paths_with_one_exact_policy_delta(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_change(
            "src/rt/existing.c", fixture.source.replace("return 0", "return 1"), "source edit")
        candidate_policy_bytes = fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy,
            candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]),
        )
        result = fixture.refresh(
            "docs/guide.md", "src/rt/existing.c",
            trusted_ledger=fixture.detailed_ledger(),
            trusted_baseline_ledger=fixture.trusted_ledger,
            trusted_candidate_policy=blessed,
            policy_delta_authority=authority,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertEqual(refreshed["refresh"]["refreshed_paths"],
                         ["docs/guide.md", "src/rt/existing.c"])
        self.assertEqual(
            self._entry(fixture, "assets/public_source_profile.json")["sha256"],
            hashlib.sha256(candidate_policy_bytes).hexdigest(),
        )

    def test_refresh_without_delta_flags_still_refuses_policy_change(self) -> None:
        """The plain refresh route keeps refusing a changed candidate policy;
        the blessed-delta flags are the only way across."""
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        result = fixture.refresh("docs/guide.md")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_POLICY_MISMATCH", result.stderr)

    def test_policy_contexts_are_separate(self) -> None:
        """The trusted snapshot must be validated under the baseline policy and
        the export built under the blessed candidate policy; a swap mutant of
        either context fails this test."""
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy,
            candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]),
        )
        baseline_digest = publication_policy.canonical_digest(
            json.loads(fixture.trusted_policy.read_text(encoding="utf-8")))
        candidate_digest = publication_policy.canonical_digest(
            json.loads(blessed.read_text(encoding="utf-8")))
        self.assertNotEqual(baseline_digest, candidate_digest)

        seen_snapshots: list[tuple[str, str]] = []
        seen_exports: list[str] = []
        original_snapshot = provenance_ledger._validate_public_snapshot
        original_export = provenance_ledger._refresh_export_bytes

        def capture_snapshot(
            document: dict, *, tree, policy, label: str
        ) -> dict[str, Any]:
            seen_snapshots.append((label, publication_policy.canonical_digest(policy.document)))
            return cast(
                dict[str, Any],
                original_snapshot(document, tree=tree, policy=policy, label=label),
            )

        def capture_export(*, candidate, policy, ledger_bytes: bytes) -> bytes:
            seen_exports.append(publication_policy.canonical_digest(policy.document))
            return cast(
                bytes,
                original_export(candidate=candidate, policy=policy, ledger_bytes=ledger_bytes),
            )

        with mock.patch.object(provenance_ledger, "_validate_public_snapshot",
                               side_effect=capture_snapshot), \
             mock.patch.object(provenance_ledger, "_refresh_export_bytes",
                               side_effect=capture_export):
            provenance_ledger.refresh_reviewed(
                trusted_ledger=fixture.trusted_ledger,
                candidate_tree=str(fixture.repo),
                trusted_tree=fixture.baseline,
                paths=["docs/guide.md"],
                trusted_policy=fixture.trusted_policy,
                trusted_manifest=fixture.trusted_manifest,
                trusted_candidate_policy=blessed,
                policy_delta_authority=authority,
            )
        self.assertTrue(seen_snapshots, "the trusted snapshot must be validated")
        for _label, digest in seen_snapshots:
            self.assertEqual(digest, baseline_digest,
                             "the trusted baseline must be validated under the baseline policy")
        self.assertTrue(seen_exports, "the export must be rebuilt")
        for digest in seen_exports:
            self.assertEqual(digest, candidate_digest,
                             "the export must be built under the blessed candidate policy")

    def test_candidate_boundary_guard_is_load_bearing_mutation(self) -> None:
        """A blessed delta that removes the include of a *tracked* path must be
        refused by the candidate public boundary; removing both boundary guards
        is the mutant this test kills."""
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=("NOTICE.md",))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy,
            candidate_policy=blessed,
            allowed=self._allow(include_removed=["NOTICE.md"]),
        )
        original = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed,
            policy_delta_authority=authority,
        )
        self.assertNotEqual(original.returncode, 0)
        self.assertIn("CANDIDATE_PUBLIC_BOUNDARY", original.stderr)

        mutant_root = fixture.tmp / "mutant-boundary"
        (mutant_root / "tools").mkdir(parents=True)
        mutant_source = REFRESH_TOOL.read_text(encoding="utf-8")
        scope_needle = "if _public_scope(candidate, candidate_policy) != _public_scope(trusted, policy):"
        self.assertIn(scope_needle, mutant_source)
        boundary_needle = "if candidate_policy.resolve(path).disposition != \"included\""
        self.assertIn(boundary_needle, mutant_source)
        mutant_source = mutant_source.replace(
            boundary_needle,
            "if candidate_policy.resolve(path).disposition != \"included\" and False  # mutation",
            1,
        )
        mutant_source = mutant_source.replace(
            scope_needle,
            "if False:  # mutation removes the scope guard",
            1,
        )
        (mutant_root / "tools" / "provenance_ledger.py").write_text(mutant_source, encoding="utf-8")
        shutil.copy2(ROOT / "tools" / "public_export.py", mutant_root / "tools" / "public_export.py")
        shutil.copy2(ROOT / "tools" / "publication_policy.py", mutant_root / "tools" / "publication_policy.py")
        (mutant_root / "tools" / "nk_core").mkdir()
        shutil.copy2(
            ROOT / "tools" / "nk_core" / "git_isolation.py",
            mutant_root / "tools" / "nk_core" / "git_isolation.py",
        )
        mutant = subprocess.run(
            [
                sys.executable, str(mutant_root / "tools" / "provenance_ledger.py"), "refresh-reviewed",
                "--trusted-ledger", str(fixture.trusted_ledger),
                "--candidate-tree", str(fixture.repo), "--trusted-tree", fixture.baseline,
                "--trusted-policy", str(fixture.trusted_policy),
                "--trusted-manifest", str(fixture.trusted_manifest),
                "--trusted-candidate-policy", str(blessed),
                "--policy-delta-authority", str(authority),
                "--paths", "docs/guide.md",
            ], cwd=ROOT, env=isolated_git_env(root=fixture.repo), capture_output=True, text=True,
        )
        self.assertEqual(mutant.returncode, 0, mutant.stderr)

    # -- negative: argument and authority discipline -----------------------
    def test_delta_args_must_be_paired(self) -> None:
        fixture = _RefreshFixture(self)
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow())
        for kwargs, code in (
            ({"trusted_candidate_policy": blessed}, "POLICY_DELTA_ARGUMENT_REQUIRED"),
            ({"policy_delta_authority": authority}, "POLICY_DELTA_ARGUMENT_REQUIRED"),
        ):
            with self.subTest(kwargs=sorted(kwargs)):
                result = fixture.refresh("docs/guide.md", **cast(Any, kwargs))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(code, result.stderr)

    def test_empty_delta_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        blessed = fixture.external_policy_copy()  # equals the baseline
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow())
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_EMPTY", result.stderr)

    def test_candidate_policy_cannot_be_its_own_authority(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        in_tree = fixture.repo / "assets/public_source_profile.json"
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=in_tree,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=in_tree, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("TRUSTED_INPUT_CANDIDATE_CONTROLLED", result.stderr)

    def test_stale_blessed_candidate_policy_is_refused(self) -> None:
        """A blessed policy that matches neither the baseline nor the candidate
        tree's actual policy must fail on the candidate byte comparison."""
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        # The blessed copy removes TODO.md AND AGENTS.md; the candidate tree
        # only removed TODO.md, so the blessed bytes are stale for the tree.
        policy_path = fixture.repo / "assets/public_source_profile.json"
        stale_document = json.loads(policy_path.read_text(encoding="utf-8"))
        stale_document["include_paths"] = sorted(
            set(stale_document["include_paths"]) - {fixture.PHANTOM_INCLUDE, "AGENTS.md"})
        stale_blessed = fixture.tmp / "stale-candidate-policy.json"
        stale_blessed.write_text(json.dumps(stale_document, indent=2) + "\n", encoding="utf-8")
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=stale_blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE, "AGENTS.md"]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=stale_blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_POLICY_MISMATCH", result.stderr)

    def test_wrong_authority_digests_are_refused(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        blessed = fixture.external_policy_copy()
        baseline_digest = hashlib.sha256(fixture.trusted_policy.read_bytes()).hexdigest()
        candidate_digest = hashlib.sha256(blessed.read_bytes()).hexdigest()
        wrong = "0" * 64
        for override, expected in (
            ({"baseline_digest": wrong}, "POLICY_DELTA_BASELINE_DIGEST_MISMATCH"),
            ({"candidate_digest": wrong}, "POLICY_DELTA_CANDIDATE_DIGEST_MISMATCH"),
        ):
            with self.subTest(expected=expected):
                authority = fixture.policy_delta_authority(
                    baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
                    allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]),
                    baseline_digest=override.get("baseline_digest", baseline_digest),
                    candidate_digest=override.get("candidate_digest", candidate_digest),
                )
                result = fixture.refresh(
                    "docs/guide.md",
                    trusted_candidate_policy=blessed, policy_delta_authority=authority)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(expected, result.stderr)

    # -- negative: bounded delta only --------------------------------------
    def test_extra_include_removal_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        # Remove both a phantom and a phantom second entry to exceed the approval.
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE, "AGENTS.md"))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_UNAUTHORIZED", result.stderr)

    def test_extra_include_addition_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,),
                                   add=("docs/research/competitive/phantom.md",))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_UNAUTHORIZED", result.stderr)

    def test_exclude_and_rule_mutations_are_refused(self) -> None:
        fixture = _RefreshFixture(self, excluded=("docs/private/plan.md",))
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        policy_path = fixture.repo / "assets/public_source_profile.json"
        baseline_policy = json.loads(policy_path.read_text(encoding="utf-8"))
        exclude_mutant = json.loads(json.dumps(baseline_policy))
        exclude_mutant["exclude_paths"] = [
            p for p in exclude_mutant["exclude_paths"] if p != "docs/private/plan.md"]
        fixture.commit_change(
            "assets/public_source_profile.json",
            json.dumps(exclude_mutant, indent=2) + "\n", "exclude mutation",
        )
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_UNAUTHORIZED", result.stderr)

        # A rule-level change (rule_changes non-empty) is likewise unauthorized.
        rule_mutant = json.loads(json.dumps(baseline_policy))
        rule_mutant["build_mode"] = "PUBLIC_SAFE=mutant"
        fixture.commit_change(
            "assets/public_source_profile.json",
            json.dumps(rule_mutant, indent=2) + "\n", "rule mutation",
        )
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_UNAUTHORIZED", result.stderr)

    def test_rule_change_authority_is_rejected_at_load(self) -> None:
        """V1 cannot bind rule-level changes by key name alone, so an authority
        that tries to allow them is invalid on its face."""
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE],
                                rule_changes=["build_mode"]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_AUTHORITY_INVALID", result.stderr)

    def _commit_rule_change(self, fixture: _RefreshFixture) -> tuple[dict, dict]:
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        baseline = json.loads(fixture.trusted_policy.read_text(encoding="utf-8"))
        candidate = json.loads(json.dumps(baseline))
        candidate["build_mode"] = "PUBLIC_SAFE=reviewed"
        fixture.commit_change(
            "assets/public_source_profile.json", json.dumps(candidate, indent=2) + "\n", "rule change")
        return baseline, candidate

    def _bound(self, key: str, baseline: dict, candidate: dict) -> dict:
        return {
            "key": key,
            "baseline_sha256": provenance_ledger.policy_rule_value_sha256(baseline, key),
            "candidate_sha256": provenance_ledger.policy_rule_value_sha256(candidate, key),
        }

    def test_v2_rule_change_bound_to_its_values_is_authorized(self) -> None:
        fixture = _RefreshFixture(self)
        baseline, candidate = self._commit_rule_change(fixture)
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed, schema_version=2,
            allowed=self._allow(rule_changes=[self._bound("build_mode", baseline, candidate)]))
        result = fixture.refresh(
            "docs/guide.md", trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_v2_rule_change_bound_to_another_value_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        baseline, candidate = self._commit_rule_change(fixture)
        blessed = fixture.external_policy_copy()
        reviewed = dict(candidate, build_mode="PUBLIC_SAFE=something-else")
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed, schema_version=2,
            allowed=self._allow(rule_changes=[self._bound("build_mode", baseline, reviewed)]))
        result = fixture.refresh(
            "docs/guide.md", trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_RULE_VALUE_MISMATCH", result.stderr)

    def test_v2_rule_changes_must_be_bound_and_present(self) -> None:
        """A V2 rule change named without its values, or a V2 delta with none, is invalid on its face."""
        for rule_changes in (["build_mode"], []):
            with self.subTest(rule_changes=rule_changes):
                fixture = _RefreshFixture(self)
                self._commit_rule_change(fixture)
                blessed = fixture.external_policy_copy()
                authority = fixture.policy_delta_authority(
                    baseline_policy=fixture.trusted_policy, candidate_policy=blessed, schema_version=2,
                    allowed=self._allow(rule_changes=rule_changes))
                result = fixture.refresh(
                    "docs/guide.md", trusted_candidate_policy=blessed, policy_delta_authority=authority)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("POLICY_DELTA_AUTHORITY_INVALID", result.stderr)

    def test_v2_cannot_bind_a_path_list_as_a_rule(self) -> None:
        fixture = _RefreshFixture(self)
        baseline, candidate = self._commit_rule_change(fixture)
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed, schema_version=2,
            allowed=self._allow(rule_changes=[
                self._bound("build_mode", baseline, candidate),
                {"key": "include_paths", "baseline_sha256": None, "candidate_sha256": "0" * 64},
            ]))
        result = fixture.refresh(
            "docs/guide.md", trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("POLICY_DELTA_AUTHORITY_INVALID", result.stderr)

    def test_mixed_new_path_with_delta_refresh_is_refused(self) -> None:
        """A candidate that also adds a genuinely new path (policy untouched for
        it) must be told to use admission, not silently refreshed."""
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        # Add a new tracked path WITHOUT extending the policy include, so the
        # policy delta itself stays the exact approved removal.
        fixture._write("docs/research/competitive/unadmitted.md", "# Unadmitted\n")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "new path, policy untouched"],
                       cwd=fixture.repo, check=True, capture_output=True)
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(
            any(code in result.stderr for code in ("NEW_PATH_REFUSED", "CANDIDATE_PUBLIC_BOUNDARY")),
            result.stderr,
        )
        self.assertIn("admit-new-reviewed", result.stderr)

    def test_unrequested_manifest_change_with_delta_is_refused(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        fixture.commit_policy_delta(remove=(fixture.PHANTOM_INCLUDE,))
        (fixture.repo / "assets/release_manifest.json").write_text(
            '{"name": "substituted", "components": []}\n', encoding="utf-8")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "manifest substitution"], cwd=fixture.repo,
                       check=True, capture_output=True)
        blessed = fixture.external_policy_copy()
        authority = fixture.policy_delta_authority(
            baseline_policy=fixture.trusted_policy, candidate_policy=blessed,
            allowed=self._allow(include_removed=[fixture.PHANTOM_INCLUDE]))
        result = fixture.refresh(
            "docs/guide.md",
            trusted_candidate_policy=blessed, policy_delta_authority=authority)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CANDIDATE_TREE_STALE", result.stderr)


class PolicyDeltaV3DocumentTests(unittest.TestCase):
    """The V3 policy-delta document (#1673): derivation, canonical bytes and the strict parse."""

    BASE = {
        "name": "v3-synthetic", "exclude_paths": ["docs/private.md"], "include_paths": ["README.md"],
        "notes": "before",
    }

    def _derive(self, candidate: dict, files: dict[str, bytes] | None = None) -> dict:
        files = files or {}
        return cast(dict[str, Any], provenance_ledger.derive_policy_delta_v3(
            self.BASE, candidate,
            lambda path: hashlib.sha256(files[path]).hexdigest() if path in files else None,
        ))

    def _parse(self, document: dict) -> None:
        provenance_ledger._read_policy_delta_v3_document(provenance_ledger.policy_delta_v3_bytes(document))

    def _valid(self) -> dict:
        return self._derive(dict(self.BASE, include_paths=["README.md", "docs/new.md"]), {"docs/new.md": b"# new\n"})

    def test_derivation_binds_each_added_path_and_each_rule_value(self) -> None:
        candidate = dict(self.BASE, include_paths=["README.md", "docs/new.md"], notes="after",
                         exclude_paths=[])
        document = self._derive(candidate, {"docs/new.md": b"# new\n"})
        self.assertEqual(document["include_added"],
                         [{"path": "docs/new.md", "sha256": hashlib.sha256(b"# new\n").hexdigest()}])
        self.assertEqual(document["exclude_removed"], ["docs/private.md"])
        self.assertEqual(document["rule_changes"], [{
            "key": "notes",
            "baseline_sha256": provenance_ledger.policy_rule_value_sha256(self.BASE, "notes"),
            "candidate_sha256": provenance_ledger.policy_rule_value_sha256(candidate, "notes"),
        }])
        raw = provenance_ledger.policy_delta_v3_bytes(document)
        self.assertTrue(raw.endswith(b"\n") and b"\r" not in raw)
        self.assertEqual(provenance_ledger.policy_delta_v3_name(raw), hashlib.sha256(raw).hexdigest())
        self.assertTrue(provenance_ledger.is_policy_delta_v3(raw))
        self._parse(document)

    def test_derivation_refuses_an_empty_change_a_missing_file_and_a_control_path(self) -> None:
        cases = {
            "POLICY_DELTA_EMPTY": (dict(self.BASE), {}),
            "POLICY_DELTA_ADDED_PATH_MISSING": (dict(self.BASE, include_paths=["README.md", "docs/gone.md"]), {}),
            "POLICY_DELTA_PATH_FORBIDDEN": (
                dict(self.BASE, include_paths=["README.md", "PUBLIC_EXPORT.json"]), {"PUBLIC_EXPORT.json": b"{}"}),
        }
        for code, (candidate, files) in cases.items():
            with self.subTest(code=code), self.assertRaises(provenance_ledger.RefreshError) as caught:
                self._derive(candidate, files)
            self.assertEqual(caught.exception.code, code)

    def test_the_parse_refuses_every_malformed_shape(self) -> None:
        valid = self._valid()
        malformed = {
            "extra key": dict(valid, approved=True),
            "missing key": {key: value for key, value in valid.items() if key != "rule_changes"},
            "wrong schema": dict(valid, schema_version=2),
            "unsorted list": dict(valid, exclude_added=["docs/z.md", "docs/a.md"]),
            "duplicate path": dict(valid, exclude_added=["docs/a.md", "docs/a.md"]),
            "contradicting lists": dict(valid, exclude_added=["docs/new.md"]),
            "added path without a digest": dict(valid, include_added=[{"path": "docs/new.md"}]),
            "uppercase digest": dict(valid, include_added=[{"path": "docs/new.md", "sha256": "A" * 64}]),
            "non-NFC path": dict(valid, include_removed=["docs/cafe\u0301.md"]),
            "control character": dict(valid, include_removed=["docs/a\u0007.md"]),
            "rule on a path list": dict(valid, rule_changes=[
                {"key": "include_paths", "baseline_sha256": None, "candidate_sha256": "a" * 64}]),
            "rule that changes nothing": dict(valid, rule_changes=[
                {"key": "notes", "baseline_sha256": "a" * 64, "candidate_sha256": "a" * 64}]),
            "no change at all": dict(valid, include_added=[]),
        }
        for label, document in malformed.items():
            with self.subTest(label), self.assertRaises(provenance_ledger.RefreshError) as caught:
                self._parse(document)
            self.assertEqual(caught.exception.code, "POLICY_DELTA_AUTHORITY_INVALID", label)
        with self.assertRaises(provenance_ledger.RefreshError) as caught:
            provenance_ledger._read_policy_delta_v3_document(
                provenance_ledger.policy_delta_v3_bytes(valid).replace(b'"kind"', b'"kind": "x", "kind"', 1))
        self.assertEqual(caught.exception.code, "POLICY_DELTA_AUTHORITY_INVALID")
        with self.assertRaises(provenance_ledger.RefreshError) as caught:
            self._parse(dict(valid, include_removed=["assets/public_source_profile.json"]))
        self.assertEqual(caught.exception.code, "POLICY_DELTA_PATH_FORBIDDEN")

    def test_the_canonical_profile_form_is_shared(self) -> None:
        document = {"include_paths": ["b", "a", "a"], "exclude_paths": ["z"], "name": "x"}
        raw = provenance_ledger.canonical_profile_bytes(document)
        self.assertEqual(json.loads(raw)["include_paths"], ["a", "b"])
        self.assertEqual(list(json.loads(raw)), ["include_paths", "exclude_paths", "name"])
        with self.assertRaises(ValueError):
            provenance_ledger.canonical_profile_bytes({"include_paths": "a", "exclude_paths": []})


class TransactionalOutputTests(unittest.TestCase):
    """Generated control files are written all-or-nothing (Sections 8/12).

    A refresh writes ledger + export; an admission writes policy + ledger +
    export.  A partial failure must leave the candidate worktree in the
    complete old state, never a hybrid, and stale ``admission`` ancestry must
    not survive a later refresh by accident.
    """

    def _head_bytes(self, fixture: _RefreshFixture, relative: str) -> bytes:
        return cast(
            bytes,
            run_git(
                ["show", f"HEAD:{relative}"], cwd=fixture.repo, check=True, capture_output=True
            ).stdout,
        )

    def _assert_repo_clean(self, fixture: _RefreshFixture) -> None:
        status = run_git(["status", "--porcelain"], cwd=fixture.repo,
                         check=True, capture_output=True, text=True).stdout
        self.assertEqual(status, "", f"worktree must be clean after rollback: {status}")
        stray = [
            path.name for path in fixture.repo.rglob(".provenance-stage-*")]
        stray += [
            path.name for path in fixture.repo.rglob(".provenance-rollback-*")]
        self.assertEqual(stray, [], "staged temporaries must be cleaned up")

    def test_refresh_promotion_failure_rolls_back_every_file(self) -> None:
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        original_ledger = self._head_bytes(fixture, "assets/public_provenance_ledger.json")
        original_export = self._head_bytes(fixture, "PUBLIC_EXPORT.json")
        real_replace = provenance_ledger.os.replace

        for fail_at in (1, 2):
            with self.subTest(fail_at=fail_at):
                calls = {"count": 0}

                def flaky_replace(source, destination, calls=calls, fail_at=fail_at):
                    calls["count"] += 1
                    if calls["count"] == fail_at:
                        raise OSError("injected promotion failure")
                    return real_replace(source, destination)

                with mock.patch.object(provenance_ledger.os, "replace",
                                       side_effect=flaky_replace):
                    with self.assertRaises(provenance_ledger.RefreshError) as ctx:
                        provenance_ledger.refresh_reviewed(
                            trusted_ledger=fixture.trusted_ledger,
                            candidate_tree=str(fixture.repo),
                            trusted_tree=fixture.baseline,
                            paths=["docs/guide.md"],
                            trusted_policy=fixture.trusted_policy,
                            trusted_manifest=fixture.trusted_manifest,
                        )
                self.assertEqual(ctx.exception.code, "REFRESH_OUTPUT_ERROR")
                self.assertEqual(
                    self._head_bytes(fixture, "assets/public_provenance_ledger.json"),
                    original_ledger,
                )
                self.assertEqual(self._head_bytes(fixture, "PUBLIC_EXPORT.json"), original_export)
                self._assert_repo_clean(fixture)

    def test_admission_promotion_failure_rolls_back_every_file(self) -> None:
        fixture = _RefreshFixture(self)
        new_doc = "docs/research/competitive/transactional.md"
        fixture.add_new_path(new_doc, "# Snapshot\n")
        digest = hashlib.sha256((fixture.repo / new_doc).read_bytes()).hexdigest()
        authority = fixture.admission_authority({
            "path": new_doc, "sha256": digest,
            "classification": "reviewed_documentation",
            "origin": "synthetic fixture documentation",
        })
        original_ledger = self._head_bytes(fixture, "assets/public_provenance_ledger.json")
        original_export = self._head_bytes(fixture, "PUBLIC_EXPORT.json")
        original_policy = self._head_bytes(fixture, "assets/public_source_profile.json")
        real_replace = provenance_ledger.os.replace

        for fail_at in (1, 2, 3):
            with self.subTest(fail_at=fail_at):
                calls = {"count": 0}

                def flaky_replace(source, destination, calls=calls, fail_at=fail_at):
                    calls["count"] += 1
                    if calls["count"] == fail_at:
                        raise OSError("injected promotion failure")
                    return real_replace(source, destination)

                with mock.patch.object(provenance_ledger.os, "replace",
                                       side_effect=flaky_replace):
                    with self.assertRaises(provenance_ledger.RefreshError) as ctx:
                        provenance_ledger.admit_new_reviewed(
                            trusted_ledger=fixture.trusted_ledger,
                            admission_authority=authority,
                            candidate_tree=str(fixture.repo),
                            trusted_tree=fixture.baseline,
                            paths=[new_doc],
                            trusted_policy=fixture.trusted_policy,
                            trusted_manifest=fixture.trusted_manifest,
                        )
                self.assertEqual(ctx.exception.code, "ADMISSION_OUTPUT_ERROR")
                self.assertEqual(
                    self._head_bytes(fixture, "assets/public_provenance_ledger.json"),
                    original_ledger,
                )
                self.assertEqual(self._head_bytes(fixture, "PUBLIC_EXPORT.json"), original_export)
                self.assertEqual(
                    self._head_bytes(fixture, "assets/public_source_profile.json"),
                    original_policy,
                )
                self._assert_repo_clean(fixture)

    def test_admission_metadata_does_not_survive_a_later_refresh(self) -> None:
        """A refresh supersedes admission ancestry: the canonical ledger keeps
        at most one current operation block and never grows a second history."""
        fixture = _RefreshFixture(self)
        new_doc = "docs/research/competitive/snapshot.md"
        fixture.add_new_path(new_doc, "# Snapshot\n")
        digest = hashlib.sha256((fixture.repo / new_doc).read_bytes()).hexdigest()
        authority = fixture.admission_authority({
            "path": new_doc, "sha256": digest,
            "classification": "reviewed_documentation",
            "origin": "synthetic fixture documentation",
        })
        result = fixture.admit(new_doc, authority=authority)
        self.assertEqual(result.returncode, 0, result.stderr)
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "provenance: admit snapshot"],
                       cwd=fixture.repo, check=True, capture_output=True)
        admitted_ref = fixture._git("rev-parse", "HEAD")
        snapshot = fixture.tmp / "post-admission.json"
        shutil.copy2(fixture.repo / "assets/public_provenance_ledger.json", snapshot)
        policy_copy = fixture.tmp / "post-admission-policy.json"
        shutil.copy2(fixture.repo / "assets/public_source_profile.json", policy_copy)
        admitted_ledger = json.loads(snapshot.read_text(encoding="utf-8"))
        self.assertIn("admission", admitted_ledger)

        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "post-admission doc edit")
        result = fixture.refresh(
            "docs/guide.md",
            trusted_ledger=snapshot,
            trusted_tree=admitted_ref,
            trusted_baseline_ledger=None,
            trusted_policy=policy_copy,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertNotIn("admission", refreshed,
                         "a refresh must not carry stale admission ancestry forward")
        self.assertEqual(refreshed["refresh"]["workflow"], "refresh-reviewed")

    def test_second_admission_replaces_not_accumulates_metadata(self) -> None:
        fixture = _RefreshFixture(self)
        first = "docs/research/competitive/first.md"
        fixture.add_new_path(first, "# First\n")
        digest = hashlib.sha256((fixture.repo / first).read_bytes()).hexdigest()
        result = fixture.admit(first, authority=fixture.admission_authority({
            "path": first, "sha256": digest,
            "classification": "reviewed_documentation",
            "origin": "synthetic fixture documentation",
        }))
        self.assertEqual(result.returncode, 0, result.stderr)
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "admit first"], cwd=fixture.repo,
                       check=True, capture_output=True)
        first_ref = fixture._git("rev-parse", "HEAD")
        snapshot = fixture.tmp / "first-admission.json"
        shutil.copy2(fixture.repo / "assets/public_provenance_ledger.json", snapshot)
        policy_copy = fixture.tmp / "first-policy.json"
        shutil.copy2(fixture.repo / "assets/public_source_profile.json", policy_copy)

        second = "docs/research/competitive/second.md"
        fixture.add_new_path(second, "# Second\n")
        digest = hashlib.sha256((fixture.repo / second).read_bytes()).hexdigest()
        result = fixture.admit(
            second, authority=fixture.admission_authority({
                "path": second, "sha256": digest,
                "classification": "reviewed_documentation",
                "origin": "synthetic fixture documentation",
            }),
            trusted_ledger=snapshot,
            trusted_tree=first_ref,
            trusted_policy=policy_copy,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        refreshed = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        self.assertEqual(refreshed["admission"]["admitted_paths"], [second],
                         "admission metadata must describe the newest admission only")


class GeneratedControlWriteTests(unittest.TestCase):
    """Where and how the mechanical control writes are allowed to land.

    CodeQL alert #27 on PR #157 (``py/clear-text-storage-sensitive-data``,
    CWE-312/315/359) pointed at the staged write inside
    ``_write_controls_atomic``.  Its five reported sources were all the
    ``trusted_document`` read from the external trusted ledger, which CodeQL
    classifies as a secret purely because the identifier matches its
    ``maybeSecret`` name heuristic (``.*trusted.*``) -- not because any secret
    is present.  These tests replace that assertion with evidence, on both
    halves of the concern the rule names:

    * *payload* -- what the generated controls may contain.  Only public
      derivations reach them; no private authority field does.
    * *destination* -- where a generated control may be written.  The write
      lands on the literal policy-named path or is refused; it is never
      followed through an alias onto some other file.
    """

    def _require_symlinks(self, directory: Path) -> None:
        """Skip on hosts that cannot create symlinks (unprivileged Windows)."""
        probe = directory / ".symlink-probe"
        try:
            probe.symlink_to("probe-target")
        except (OSError, NotImplementedError) as error:  # pragma: no cover - host dependent
            self.skipTest(f"host cannot create symlinks: {error}")
        finally:
            if probe.is_symlink() or probe.exists():
                probe.unlink()

    # -- destination ------------------------------------------------------
    def test_symlinked_control_target_is_refused(self) -> None:
        """A symlink is refused, not followed onto whatever it names."""
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self._require_symlinks(root)
            victim = root / "victim.txt"
            victim.write_bytes(b"original victim bytes\n")
            alias = root / "control.json"
            alias.symlink_to(victim.name)

            with self.assertRaises(provenance_ledger.RefreshError) as ctx:
                provenance_ledger._write_controls_atomic(
                    [(alias, b'{"generated": true}\n')], code="REFRESH_OUTPUT_ERROR")
            self.assertEqual(ctx.exception.code, "REFRESH_OUTPUT_ERROR")
            self.assertIn("symlink", str(ctx.exception))
            self.assertEqual(victim.read_bytes(), b"original victim bytes\n")

    def test_non_regular_control_target_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            target = Path(temp) / "control.json"
            target.mkdir()
            with self.assertRaises(provenance_ledger.RefreshError) as ctx:
                provenance_ledger._write_controls_atomic(
                    [(target, b"{}\n")], code="REFRESH_OUTPUT_ERROR")
            self.assertIn("not a regular file", str(ctx.exception))

    def test_control_path_refuses_an_aliased_component(self) -> None:
        """Neither the control file nor a directory above it may be an alias."""
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self._require_symlinks(root)
            (root / "real").mkdir()
            (root / "assets").symlink_to(root / "real", target_is_directory=True)
            with self.assertRaises(provenance_ledger.RefreshError) as ctx:
                provenance_ledger._control_path(
                    root, "assets/public_provenance_ledger.json",
                    code="REFRESH_OUTPUT_INVALID")
            self.assertEqual(ctx.exception.code, "REFRESH_OUTPUT_INVALID")

            (root / "PUBLIC_EXPORT.json").symlink_to(root / "real" / "elsewhere.json")
            with self.assertRaises(provenance_ledger.RefreshError):
                provenance_ledger._control_path(
                    root, "PUBLIC_EXPORT.json", code="REFRESH_OUTPUT_INVALID")

            # The ordinary, un-aliased path still resolves normally.
            self.assertEqual(
                provenance_ledger._control_path(
                    root, "real/elsewhere.json", code="REFRESH_OUTPUT_INVALID"),
                root / "real" / "elsewhere.json",
            )

    def test_aliased_candidate_control_cannot_redirect_a_refresh(self) -> None:
        """End to end: a candidate that aliases a control file is refused.

        The generated controls are exempt from the unrequested-change rule, so
        a candidate *can* commit whatever it likes at those two paths.  Turning
        one into a symlink must not turn the mechanical write into a write on
        the file it names.
        """
        fixture = _RefreshFixture(self)
        self._require_symlinks(fixture.repo)
        victim = fixture.repo / "docs" / "guide.md"
        victim_bytes = victim.read_bytes()
        export = fixture.repo / "PUBLIC_EXPORT.json"
        export.unlink()
        try:
            export.symlink_to(Path("docs") / "guide.md")
        except (OSError, NotImplementedError) as error:  # pragma: no cover - host dependent
            self.skipTest(f"host cannot create symlinks: {error}")
        run_git(["add", "-A"], cwd=fixture.repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "candidate aliases its export"],
                       cwd=fixture.repo, check=True, capture_output=True)
        mode = run_git(
            ["ls-files", "-s", "PUBLIC_EXPORT.json"], cwd=fixture.repo,
            check=True, capture_output=True, text=True).stdout.split(" ", 1)[0]
        if mode != "120000":  # pragma: no cover - host dependent
            self.skipTest("Git did not record a symlink on this host")

        with self.assertRaises(provenance_ledger.RefreshError) as ctx:
            provenance_ledger.refresh_reviewed(
                trusted_ledger=fixture.trusted_ledger,
                candidate_tree=str(fixture.repo),
                trusted_tree=fixture.baseline,
                paths=["docs/guide.md"],
                trusted_policy=fixture.trusted_policy,
                trusted_manifest=fixture.trusted_manifest,
            )
        # Since #3658 the tree reader refuses the symlink blob itself, before any output is planned;
        # the output guard behind it (REFRESH_OUTPUT_INVALID) keeps its direct test above and the two
        # end-to-end tests below.
        self.assertEqual(ctx.exception.code, "TRUSTED_TREE_INVALID")
        self.assertEqual(victim.read_bytes(), victim_bytes,
                         "the aliased-to file must not receive the generated export")

    def _refresh_through_a_worktree_alias(self, control: str, target: Path) -> None:
        """End to end, with a tree the reader accepts: *control* is a regular blob in Git, but the
        candidate's working file is a symlink to ``docs/guide.md`` that status does not report.
        The output guard in refresh_reviewed must still refuse to write through it (#3658 review)."""
        fixture = _RefreshFixture(self)
        self._require_symlinks(fixture.repo)
        victim = fixture.repo / "docs" / "guide.md"
        victim_bytes = victim.read_bytes()
        run_git(["update-index", "--assume-unchanged", control],
                cwd=fixture.repo, check=True, capture_output=True)
        alias = fixture.repo / control
        alias.unlink()
        try:
            alias.symlink_to(target)
        except (OSError, NotImplementedError) as error:  # pragma: no cover - host dependent
            self.skipTest(f"host cannot create symlinks: {error}")
        self.assertEqual(alias.resolve(), victim.resolve())
        status = run_git(["status", "--porcelain"], cwd=fixture.repo,
                         check=True, capture_output=True, text=True).stdout
        self.assertEqual(status, "", "the alias must be invisible to status for this test")
        self.assertTrue(fixture._git("ls-tree", "HEAD", control).startswith("100644 blob "),
                        "the candidate tree must still hold a regular file for this test")

        with self.assertRaises(provenance_ledger.RefreshError) as ctx:
            provenance_ledger.refresh_reviewed(
                trusted_ledger=fixture.trusted_ledger,
                candidate_tree=str(fixture.repo),
                trusted_tree=fixture.baseline,
                paths=["docs/guide.md"],
                trusted_policy=fixture.trusted_policy,
                trusted_manifest=fixture.trusted_manifest,
            )
        self.assertEqual(ctx.exception.code, "REFRESH_OUTPUT_INVALID")
        self.assertIn(f"candidate control path {control} is a symlink", str(ctx.exception))
        self.assertEqual(victim.read_bytes(), victim_bytes,
                         "the aliased-to file must not receive a generated control")
        self.assertTrue(alias.is_symlink())

    def test_an_aliased_export_in_the_worktree_cannot_redirect_a_refresh(self) -> None:
        """The output guard for ``PUBLIC_EXPORT.json``: without it the refresh returns normally and
        ``docs/guide.md`` holds the generated export."""
        self._refresh_through_a_worktree_alias("PUBLIC_EXPORT.json", Path("docs") / "guide.md")

    def test_an_aliased_ledger_in_the_worktree_cannot_redirect_a_refresh(self) -> None:
        """The same for ``assets/public_provenance_ledger.json``, the refresh's other output, whose
        guard is a separate call."""
        self._refresh_through_a_worktree_alias(
            "assets/public_provenance_ledger.json", Path("..") / "docs" / "guide.md")

    # -- staging residue ---------------------------------------------------
    def test_failed_staging_write_leaves_no_partial_temporary(self) -> None:
        """A staging write that fails must not leave bytes beside the target.

        The staged path is registered before the write precisely so the sweep
        covers a write that never completed; without that, a partial control
        file is left in the worktree next to the real one.
        """
        fixture = _RefreshFixture(self)
        fixture.commit_change("docs/guide.md", "# Guide\n\nRevised.\n", "doc edit")
        real_named = provenance_ledger.tempfile.NamedTemporaryFile

        def failing_named(*args, **kwargs):
            handle = real_named(*args, **kwargs)

            def refuse(_data: bytes) -> int:
                raise OSError("injected staging write failure")

            handle.write = refuse
            return handle

        with mock.patch.object(provenance_ledger.tempfile, "NamedTemporaryFile",
                               side_effect=failing_named):
            with self.assertRaises(OSError):
                provenance_ledger.refresh_reviewed(
                    trusted_ledger=fixture.trusted_ledger,
                    candidate_tree=str(fixture.repo),
                    trusted_tree=fixture.baseline,
                    paths=["docs/guide.md"],
                    trusted_policy=fixture.trusted_policy,
                    trusted_manifest=fixture.trusted_manifest,
                )
        stray = sorted(path.name for path in fixture.repo.rglob(".provenance-*"))
        self.assertEqual(stray, [], "a failed staging write must leave no temporary behind")

    # -- payload -----------------------------------------------------------
    def test_no_private_authority_field_reaches_a_generated_control(self) -> None:
        """Only the record id and evidence tier cross the private boundary.

        The refresh reads a private detailed authority.  Everything that
        document carries beyond the machine-comparable trust anchor -- owner
        lanes, behaviour sources, upstream paths, review notes -- is private
        operational material and must not appear in the ledger or the export
        the command writes.
        """
        fixture = _RefreshFixture(self)
        markers = {
            "owner_lane": "PRIVATE-LANE-MARKER",
            "upstream_paths": ["PRIVATE-UPSTREAM-MARKER"],
            "behavior_sources": ["PRIVATE-BEHAVIOR-MARKER"],
            "uncertainty": ["PRIVATE-UNCERTAINTY-MARKER"],
            "reviewer_note": "PRIVATE-NOTE-MARKER",
        }
        detailed = fixture.tmp / "private-detailed.json"
        detailed.write_text(json.dumps({"records": [
            {"id": "PROV-HELPER", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["tools/helper.py"], **markers},
            {"id": "PROV-EXISTING", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": ["src/rt/existing.c"], **markers},
            {"id": "PROV-ROUTE", "classification": "project-authored-independent",
             "evidence_tier": "S", "paths": [fixture.route], **markers},
        ]}, indent=2) + "\n", encoding="utf-8")

        fixture.commit_change("tools/helper.py", fixture.helper + "# revised\n", "helper edit")
        result = fixture.refresh("tools/helper.py", trusted_ledger=detailed)
        self.assertEqual(result.returncode, 0, result.stderr)

        written = "".join(
            (fixture.repo / relative).read_text(encoding="utf-8")
            for relative in ("assets/public_provenance_ledger.json", "PUBLIC_EXPORT.json")
        )
        for marker in ("PRIVATE-LANE-MARKER", "PRIVATE-UPSTREAM-MARKER",
                       "PRIVATE-BEHAVIOR-MARKER", "PRIVATE-UNCERTAINTY-MARKER",
                       "PRIVATE-NOTE-MARKER"):
            self.assertNotIn(marker, written, f"{marker} leaked into a generated control")
        # The private authority's own location is not public data either.
        self.assertNotIn(str(detailed), written)
        self.assertNotIn(detailed.name, written)

        ledger = json.loads(
            (fixture.repo / "assets/public_provenance_ledger.json").read_text(encoding="utf-8"))
        entry = next(item for item in ledger["entries"] if item["path"] == "tools/helper.py")
        self.assertEqual(entry["classification"], "project_authored_attested")
        self.assertEqual(
            sorted(entry["evidence"]),
            ["authorship", "evidence_tier", "record_id", "source", "upstream_attribution"],
        )
        self.assertEqual(entry["evidence"]["record_id"], "PROV-HELPER")
        self.assertEqual(entry["evidence"]["evidence_tier"], "S",
                         "the public tier must be the private record's tier, verbatim")


if __name__ == "__main__":
    unittest.main()


class GeneratorClassMappingRegressions(unittest.TestCase):
    """Two defects that stopped the ledger generator writing anything.

    Both were found while refreshing a real merge queue, and both failed
    closed rather than silently mislabelling, which is why they surfaced as a
    refusal and a verifier finding rather than a bad ledger.
    """

    def test_generated_project_owned_has_a_mapping(self):
        """An unmapped classification fell through to the fail-closed default.

        ``generated-project-owned`` is a real classification in the record
        vocabulary, but ``_class_for`` had no branch for it, so a path
        carrying it resolved to ``unresolved``.  The generator then refused to
        write any ledger at all, which blocked every change touching such a
        path.
        """
        record = {
            "id": "native-player-000",
            "classification": "generated-project-owned",
            "evidence_tier": "S",
        }
        classification, evidence = provenance_ledger._class_for(
            "src/core/generated/nk_title_catalog.c", record
        )
        self.assertNotEqual(classification, "unresolved")
        self.assertEqual(classification, "generated_from_public_source")
        self.assertIn(classification, provenance_ledger.ALLOWED_CLASSES)
        self.assertEqual(evidence["record_id"], "native-player-000")

    def test_record_independent_paths_agree_across_both_code_paths(self):
        """The full generator and the refresh path must emit identical evidence.

        ``font/README.md`` is classified by its path before any record is
        consulted.  ``_refresh_class_for`` used to rebuild evidence from the
        record anyway, so the two paths emitted different evidence for
        byte-identical content and the attestation verifier reported
        CLAIM_UNBACKED on an otherwise-correct entry.
        """
        record = {
            "id": "replacement-pgf-binaries",
            "classification": "project-authored-independent",
            "evidence_tier": "N",
        }
        generated = provenance_ledger._class_for("font/README.md", record)
        refreshed = provenance_ledger._refresh_class_for("font/README.md", record)
        self.assertEqual(generated, refreshed)
        self.assertIsNone(refreshed[1].get("record_id"))


class PublicLabelTests(unittest.TestCase):
    """The public label states the trusted record's class and no more (audit F-cb647ba8, F-a366d392)."""

    RECORDS = {
        "project-authored-independent": "project_authored_attested",
        "behavior-informed": "project_authored_attested",
        "derived-translated": "upstream_derived",
        "upstream-third-party": "upstream_derived",
    }

    def _record(self, classification: str) -> dict:
        return {"id": f"rec-{classification}", "classification": classification, "evidence_tier": "S",
                "upstream_license": "MIT"}

    def test_every_set_labels_every_record_backed_class(self) -> None:
        for label_set, labels in provenance_ledger.PUBLIC_LABEL_SETS.items():
            self.assertEqual(set(labels), set(self.RECORDS), label_set)
        for detailed, public in self.RECORDS.items():
            self.assertEqual(provenance_ledger.public_class_of_detailed(detailed), public)

    def test_v1_labels_are_the_published_text(self) -> None:
        """v1 is what the public ledger carries until v2 is emitted; it must not drift."""
        v1 = provenance_ledger.PUBLIC_LABEL_SETS["v1"]
        self.assertEqual(v1["behavior-informed"], "independent implementation record")
        self.assertEqual(v1["project-authored-independent"], "independent implementation record")
        self.assertEqual(v1["upstream-third-party"], "modified_or_translated; see trusted record")
        self.assertEqual(v1["derived-translated"], "modified_or_translated; see trusted record")

    def test_v2_labels_state_no_more_than_the_record_class(self) -> None:
        v2 = provenance_ledger.PUBLIC_LABEL_SETS["v2"]
        # A behavior-informed record supports no independence claim (INDEPENDENCE_MODEL.md tier R).
        self.assertNotIn("independent", v2["behavior-informed"])
        self.assertIn("behavior-informed", v2["behavior-informed"])
        # A vendored import is not "modified" by its class: most are byte-identical.
        self.assertNotIn("modified", v2["upstream-third-party"])
        self.assertIn("upstream-third-party", v2["upstream-third-party"])
        self.assertIn("project-authored-independent", v2["project-authored-independent"])
        self.assertIn("modified_or_translated", v2["derived-translated"])
        # Each label names exactly one class, so a reader (and fork_init) can tell them apart.
        self.assertEqual(len(set(v2.values())), len(v2))

    def test_the_emitted_labels_state_no_more_than_the_record_class(self) -> None:
        """What every producer writes today: no independence for behavior-informed, no "modified" for a vendored import."""
        behavior = provenance_ledger._refresh_class_for("src/x.c", self._record("behavior-informed"))[1]
        vendored = provenance_ledger._refresh_class_for("src/x.c", self._record("upstream-third-party"))[1]
        self.assertNotIn("independent", behavior["authorship"])
        self.assertNotIn("modified", vendored["modification_status"])
        # The full generator and the hosted claim say the same.
        self.assertEqual(provenance_ledger._class_for("src/x.c", self._record("behavior-informed"))[1]["authorship"],
                         behavior["authorship"])
        self.assertEqual(
            provenance_ledger._class_for("src/x.c", self._record("upstream-third-party"))[1]["modification_status"],
            vendored["modification_status"],
        )

    def test_refresh_and_safe_claim_derive_the_same_label(self) -> None:
        import provenance_attest_verify as verifier
        for label_set in provenance_ledger.PUBLIC_LABEL_SETS:
            for detailed, public in self.RECORDS.items():
                with self.subTest(label_set=label_set, detailed=detailed):
                    record = self._record(detailed)
                    refreshed = provenance_ledger._refresh_class_for("src/x.c", record, label_set=label_set)
                    safe = verifier._safe_public_claim("src/x.c", record, label_set=label_set)
                    self.assertEqual(refreshed, safe)
                    field = provenance_ledger.PUBLIC_LABEL_FIELDS[public]
                    self.assertEqual(refreshed[1][field],
                                     provenance_ledger.PUBLIC_LABEL_SETS[label_set][detailed])

    def _ledger(self, label_set: str) -> dict:
        entries = []
        for detailed in self.RECORDS:
            classification, evidence = provenance_ledger._refresh_class_for(
                f"src/{detailed}.c", self._record(detailed), label_set=label_set,
            )
            entries.append({"path": f"src/{detailed}.c", "classification": classification, "evidence": evidence})
        entries.append({"path": "docs/a.md", "classification": "reviewed_documentation",
                        "evidence": {"source": "public documentation review"}})
        return {"entries": entries}

    def test_label_set_of_a_ledger(self) -> None:
        for label_set in provenance_ledger.PUBLIC_LABEL_SETS:
            self.assertEqual(provenance_ledger.public_label_set_of(self._ledger(label_set)), label_set)
        # A ledger with no record-backed label, or labels from no single set, gets the emitted set.
        self.assertEqual(provenance_ledger.public_label_set_of({"entries": []}),
                         provenance_ledger.PUBLIC_LABEL_SET)
        mixed = self._ledger("v2")
        mixed["entries"][1]["evidence"]["authorship"] = provenance_ledger.PUBLIC_LABEL_SETS["v1"]["behavior-informed"]
        self.assertEqual(provenance_ledger.public_label_set_of(mixed), provenance_ledger.PUBLIC_LABEL_SET)

    def test_relabel_changes_only_the_label(self) -> None:
        records = {f"src/{detailed}.c": self._record(detailed) for detailed in self.RECORDS}
        for source, target in (("v1", "v2"), ("v2", "v1")):
            with self.subTest(source=source, target=target):
                relabelled = provenance_ledger.relabel_public_ledger(self._ledger(source), records, target)
                self.assertEqual(relabelled, self._ledger(target))

    def test_relabel_leaves_unknown_text_and_foreign_record_ids_alone(self) -> None:
        records = {f"src/{detailed}.c": self._record(detailed) for detailed in self.RECORDS}
        ledger = self._ledger("v1")
        ledger["entries"][0]["evidence"]["authorship"] = "hand-written text"
        ledger["entries"][1]["evidence"]["record_id"] = "another-record"
        relabelled = provenance_ledger.relabel_public_ledger(json.loads(json.dumps(ledger)), records, "v2")
        self.assertEqual(relabelled["entries"][0]["evidence"]["authorship"], "hand-written text")
        self.assertEqual(relabelled["entries"][1]["evidence"]["authorship"],
                         provenance_ledger.PUBLIC_LABEL_SETS["v1"]["behavior-informed"])


class EditorConfigImportByteTests(unittest.TestCase):
    """A save in an EditorConfig-aware editor must not rewrite a pinned import's bytes.

    ``.gitattributes`` and the pre-commit whitespace hooks exempt vendored imports so their
    pinned blob IDs stay the same.  ``.editorconfig`` must not ask an editor to do what they
    then refuse to normalise, or saving an untouched import changes its content hash.  The
    exemption covers only imported files: project-authored files in the same trees (the
    PROVENANCE.md manifests and the files those manifests mark AUTHORED) keep the normal
    rules.  The import set is derived from those controls and manifests, not hand-picked.
    """

    # Project-authored files the trailing-whitespace hook skips only to avoid an unrelated
    # mass-format diff; an editor trimming them changes no pinned bytes.
    LEGACY_PROJECT_FILES = frozenset(
        {
            "tests/native/sched_selftest.c",
            "tools/gen_microtest.py",
            "tools/test_codegen_gate_b_encoding.py",
        }
    )
    # Manifests whose tables classify each file of an import tree as imported or AUTHORED.
    CLASSIFYING_MANIFESTS = (
        "src/rt/atrac3p/PROVENANCE.md",
        "src/rt/h264_ffmpeg_sub/PROVENANCE.md",
    )
    IMPORT_MANIFESTS = (
        "third_party/libchdr/PROVENANCE.md",
        "third_party/stb/PROVENANCE.md",
        "src/rt/atrac3p/PROVENANCE.md",
        "src/rt/h264_ffmpeg_sub/PROVENANCE.md",
        "src/rt/minimp3/PROVENANCE.md",
        "src/rt/xr/openxr/PROVENANCE.md",
    )
    MANIFEST_ROW = re.compile(r"^\|\s*`([^`]+)`\s*\|\s*([^|]+?)\s*\|")

    @staticmethod
    def _glob_regex(glob: str) -> re.Pattern[str]:
        """Translate an EditorConfig section glob (*, **, ?, [..], {a,b}) to an anchored regex."""
        out: list[str] = []
        depth = 0
        i = 0
        while i < len(glob):
            ch = glob[i]
            if glob.startswith("**", i):
                out.append(".*")
                i += 2
                continue
            if ch == "*":
                out.append("[^/]*")
            elif ch == "?":
                out.append("[^/]")
            elif ch == "[":
                end = glob.index("]", i)
                body = glob[i + 1 : end]
                out.append("[^" + re.escape(body[1:]) + "]" if body.startswith("!") else "[" + re.escape(body) + "]")
                i = end
            elif ch == "{":
                out.append("(?:")
                depth += 1
            elif ch == "}" and depth:
                out.append(")")
                depth -= 1
            elif ch == "," and depth:
                out.append("|")
            else:
                out.append(re.escape(ch))
            i += 1
        body = "".join(out)
        if "/" in glob:
            # A glob with a separator is relative to the .editorconfig directory.
            return re.compile(body.removeprefix("/") + r"\Z")
        return re.compile(r"(?:.*/)?" + body + r"\Z")

    @classmethod
    def _effective(cls, path: str) -> dict[str, str]:
        values: dict[str, str] = {}
        matches = False
        for raw in (ROOT / ".editorconfig").read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line or line.startswith(("#", ";")):
                continue
            if line.startswith("[") and line.endswith("]"):
                matches = bool(cls._glob_regex(line[1:-1]).match(path))
                continue
            if matches and "=" in line:
                key, _, value = line.partition("=")
                values[key.strip().lower()] = value.strip().lower()
        return values

    @staticmethod
    def _hook_exclude(hook_id: str) -> re.Pattern[str]:
        lines = (ROOT / ".pre-commit-config.yaml").read_text(encoding="utf-8").splitlines()
        start = next(n for n, line in enumerate(lines) if line.strip() == f"- id: {hook_id}")
        for n in range(start + 1, len(lines)):
            stripped = lines[n].strip()
            if stripped.startswith("- id:"):
                break
            if stripped.startswith("exclude:"):
                value = stripped.partition(":")[2].strip()
                if value in (">-", ">"):
                    indent = len(lines[n]) - len(lines[n].lstrip())
                    folded: list[str] = []
                    for cont in lines[n + 1 :]:
                        if cont.strip() and len(cont) - len(cont.lstrip()) <= indent:
                            break
                        folded.append(cont.strip())
                    value = " ".join(part for part in folded if part)
                return re.compile(value)
        raise AssertionError(f"pre-commit hook {hook_id} has no exclude")

    @classmethod
    def _manifest_rows(cls, manifest: str) -> dict[str, str]:
        base = manifest.rsplit("/", 1)[0]
        rows: dict[str, str] = {}
        for line in (ROOT / manifest).read_text(encoding="utf-8").splitlines():
            match = cls.MANIFEST_ROW.match(line)
            if match:
                rows[f"{base}/{match.group(1)}"] = match.group(2)
        return rows

    def _assert_import_rules_unset(self, path: str, *, final_newline: bool = True) -> None:
        values = self._effective(path)
        self.assertEqual(values.get("trim_trailing_whitespace"), "unset", path)
        if final_newline:
            self.assertEqual(values.get("insert_final_newline"), "unset", path)

    def _assert_normal_rules(self, path: str) -> None:
        values = self._effective(path)
        self.assertEqual(values.get("trim_trailing_whitespace"), "true", path)
        self.assertEqual(values.get("insert_final_newline"), "true", path)

    def test_glob_translation_follows_the_editorconfig_spec(self) -> None:
        self.assertTrue(self._glob_regex("*.py").match("tools/x.py"))
        self.assertFalse(self._glob_regex("src/*.c").match("src/rt/ge.c"))
        self.assertTrue(self._glob_regex("src/**").match("src/rt/ge.c"))
        self.assertTrue(self._glob_regex("src/{a,b}/x.{c,h}").match("src/b/x.h"))
        self.assertFalse(self._glob_regex("src/{a,b}/x.{c,h}").match("src/ab/x.c"))

    def test_precommit_and_gitattributes_whitespace_exemptions_are_editorconfig_unset(self) -> None:
        tracked = tracked_files(".")
        trim_exempt = self._hook_exclude("trailing-whitespace")
        eof_exempt = self._hook_exclude("end-of-file-fixer")
        fields = (
            subprocess.run(
                ["git", "check-attr", "-z", "--stdin", "whitespace"],
                cwd=ROOT,
                input="\0".join(tracked).encode("utf-8") + b"\0",
                capture_output=True,
                check=True,
            )
            .stdout.decode("utf-8")
            .removesuffix("\0")
            .split("\0")
        )
        attr_exempt = set()
        for path, value in zip(fields[0::3], fields[2::3], strict=True):
            if value == "unset" or "-blank-at-eol" in value.split(","):
                attr_exempt.add(path)
        precommit_trim = {p for p in tracked if trim_exempt.match(p)} - self.LEGACY_PROJECT_FILES
        precommit_eof = {p for p in tracked if eof_exempt.match(p)}
        for anchor in (
            "src/core/nk_psp_aes.c",
            "src/core/nk_psp_sha1.h",
            "tests/fixtures/fonts/gudea/OFL.txt",
            "src/rt/atrac3p/LICENSE.LGPLv2.1.txt",
        ):
            self.assertIn(anchor, precommit_trim, "the pre-commit exclude parse lost an import")
        self.assertIn("src/rt/h264_ffmpeg_sub/libavcodec/h264_mc_template.c", attr_exempt)
        for path in sorted(precommit_trim | attr_exempt):
            with self.subTest(path=path):
                self._assert_import_rules_unset(path, final_newline=False)
        for path in sorted(precommit_eof):
            with self.subTest(path=path):
                self.assertEqual(self._effective(path).get("insert_final_newline"), "unset", path)

    def test_files_with_upstream_whitespace_are_never_normalised(self) -> None:
        for path in tracked_files("."):
            file = ROOT / path
            data = file.read_bytes() if file.is_file() else b""
            if not data or b"\0" in data[:8192] or path in self.LEGACY_PROJECT_FILES:
                continue
            values = self._effective(path)
            if re.search(rb"[ \t]\r?$", data, re.MULTILINE):
                with self.subTest(path=path, rule="trim_trailing_whitespace"):
                    self.assertNotEqual(values.get("trim_trailing_whitespace"), "true", path)
            if not data.endswith(b"\n"):
                with self.subTest(path=path, rule="insert_final_newline"):
                    self.assertNotEqual(values.get("insert_final_newline"), "true", path)

    def test_manifest_imports_are_exempt_and_authored_files_keep_the_text_rules(self) -> None:
        authored: list[str] = []
        imported: list[str] = []
        for manifest in self.CLASSIFYING_MANIFESTS:
            for path, kind in self._manifest_rows(manifest).items():
                if kind.startswith("AUTHORED"):
                    authored.append(path)
                elif kind.startswith("imported"):
                    imported.append(path)
        self.assertIn("src/rt/atrac3p/atrac3p_api.c", authored)
        self.assertIn("src/rt/h264_ffmpeg_sub/nk_h264_api.c", authored)
        self.assertIn("src/rt/atrac3p/libavcodec/config.h", authored)
        self.assertIn("src/rt/atrac3p/libavcodec/atrac3plusdec.c", imported)
        for path in authored:
            with self.subTest(path=path, kind="authored"):
                self.assertTrue((ROOT / path).is_file(), f"{path} is not a tracked file")
                self._assert_normal_rules(path)
        for path in imported:
            with self.subTest(path=path, kind="imported"):
                self.assertTrue((ROOT / path).is_file(), f"{path} is not a tracked file")
                self._assert_import_rules_unset(path)

    def test_a_normal_project_file_keeps_the_text_rules(self) -> None:
        self._assert_normal_rules("src/rt/ge.c")
        self._assert_normal_rules("tools/provenance_ledger.py")

    def test_import_manifests_keep_the_text_rules(self) -> None:
        for manifest in self.IMPORT_MANIFESTS:
            with self.subTest(path=manifest):
                self.assertTrue((ROOT / manifest).is_file(), f"{manifest} is not a tracked manifest")
                self._assert_normal_rules(manifest)


#: A project test the test-file class rule admits: the project's header, a TestCase, the runner.
RULE_GOOD_PY = (
    b"#!/usr/bin/env python3\n"
    b"# SPDX-License-Identifier: GPL-3.0-or-later\n"
    b"# Copyright (C) 2026 the Nakagawa Recomp authors\n"
    b"\n"
    b'"""A synthetic project test."""\n'
    b"\n"
    b"import sys\n"
    b"import unittest\n"
    b"from pathlib import Path\n"
    b"\n"
    b"ROOT = Path(__file__).resolve().parents[1]\n"
    b"if str(ROOT) not in sys.path:\n"
    b"    sys.path.insert(0, str(ROOT))\n"
    b"\n"
    b"\n"
    b"class WidgetTests(unittest.TestCase):\n"
    b"    def test_one(self) -> None:\n"
    b"        self.assertEqual(1, 1)\n"
    b"\n"
    b"\n"
    b'if __name__ == "__main__":\n'
    b"    unittest.main()\n"
)
#: A native test: the rule does not cover C (its build files decide what links it).
RULE_GOOD_C = (
    b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
    b"/* Copyright (C) 2026 the Nakagawa Recomp authors */\n"
    b"\n"
    b"#include <stdio.h>\n"
    b"\n"
    b"int main(void)\n"
    b"{\n"
    b'    puts("ok");\n'
    b"    return 0;\n"
    b"}\n"
)


def _rule_py(body: bytes = b"", *, header: bytes | None = None) -> bytes:
    """``RULE_GOOD_PY`` with another header, or with ``body`` after the docstring."""
    good = RULE_GOOD_PY
    if header is not None:
        good = header + good[good.index(b"\n\n") + 1:]
    split = good.index(b"import sys\n")
    return good[:split] + body + good[split:]


def _rule_tail(body: bytes) -> bytes:
    """``RULE_GOOD_PY`` with module-level ``body`` before the entry point."""
    split = RULE_GOOD_PY.index(b'if __name__ == "__main__":')
    return RULE_GOOD_PY[:split] + body + RULE_GOOD_PY[split:]


class TestFileClassRuleTests(unittest.TestCase):
    """The trusted test-file class rule (owner decision 2026-11-28, #3231).

    A new project Python test needs no exact record, admission or policy delta when the rule
    admits it from its path, its bytes and the tree around it. Every case here that the rule
    refuses stays on the per-path route, and each refusal is pinned to its own reason, so
    removing one condition fails its case. Failing-before: ``rule_refusal_for_test_file`` did
    not exist, so every new test needed the three private records; the review of #3263 found
    the cases in ``test_review_bypass_rows_are_refused`` accepted by its first version.
    """

    PY = "tools/test_widget_rule.py"

    def refusal(self, path: str, raw: bytes, others: dict[str, bytes] | None = None) -> str | None:
        reason: str | None = provenance_ledger.rule_refusal_for_test_file(path, {path: raw, **(others or {})})
        return reason

    def assert_refused(self, reason: str, raw: bytes, others: dict[str, bytes] | None = None,
                       path: str | None = None) -> None:
        self.assertIn(reason, self.refusal(path or self.PY, raw, others) or "<admitted>")

    def test_a_project_test_is_admitted(self) -> None:
        self.assertIsNone(self.refusal(self.PY, RULE_GOOD_PY))
        self.assertIsNone(self.refusal("tools/test_other_rule.py", RULE_GOOD_PY.replace(b"#!/usr/bin/env python3\n", b"")))
        # Another test, a document, the controls and the shard weights may name it.
        self.assertIsNone(self.refusal(self.PY, RULE_GOOD_PY, {
            "tools/test_user.py": b"from test_widget_rule import WidgetTests\n",
            "docs/TESTING.md": b"Run `python -m unittest tools.test_widget_rule`.\n",
            "tools/ci_test_weights.json": b'{"tools/test_widget_rule.py": 1}\n',
            "assets/public_source_profile.json": b'{"include_paths": ["tools/test_widget_rule.py"]}\n',
        }))
        # The common module-level shapes of a test: unittest names, a TYPE_CHECKING import, a
        # try block of imports, an IsolatedAsyncioTestCase through a base class the module defines.
        self.assertIsNone(self.refusal(self.PY, _rule_tail(
            b"from typing import TYPE_CHECKING\n"
            b"if TYPE_CHECKING:\n    import json\n"
            b"try:\n    import tomllib\nexcept ImportError:\n    tomllib = None\n"
            b"from unittest import IsolatedAsyncioTestCase\n"
            b"class _Base(IsolatedAsyncioTestCase):\n    pass\n"
            b"class Derived(_Base):\n    async def test_two(self) -> None:\n        pass\n\n\n"
        ).replace(b"class WidgetTests(unittest.TestCase):\n    def test_one(self) -> None:\n        self.assertEqual(1, 1)\n",
                  b"class WidgetHelpers:\n    pass\n")))

    def test_a_file_named_like_a_test_outside_the_shapes_is_not_admitted(self) -> None:
        for path in ("src/test_widget.c", "tools/sub/test_widget.py", "tools/test_widget.sh",
                     "tools/test_widget.ps1", "tests/native/widget_selftest.h", "tests/native/widget_helper.c",
                     "tests/native/test_widget.c", "tests/native/widget_selftest.c",
                     "tests/native/test_widget.py", "tests/fixtures/widget/test_data.py",
                     "tools/Test_widget.py", "tools/test_widget.py.bak", "tools/test___init__.py",
                     "tools/test_.py", "tools/test_widget__x.py", "tools/test_widgé.py"):
            with self.subTest(path=path):
                self.assertIn("the path is not tools/test_<name>.py", self.refusal(path, RULE_GOOD_PY) or "")
                self.assertFalse(provenance_ledger.is_rule_test_path(path))

    def test_implementation_under_a_test_name_is_not_admitted(self) -> None:
        tool = (b"#!/usr/bin/env python3\n# SPDX-License-Identifier: GPL-3.0-or-later\n"
                b"# Copyright (C) 2026 the Nakagawa Recomp authors\n\n"
                b"def run(path):\n    return open(path).read()\n")
        self.assert_refused("no unittest.TestCase subclass with a test method", tool)
        self.assert_refused("no unittest.TestCase subclass with a test method", tool + (
            b"class NotATestCase:\n    pass\n\n\nclass T(NotATestCase):\n    def test(self):\n        pass\n"))
        self.assert_refused("no unittest.TestCase subclass with a test method", RULE_GOOD_PY.replace(
            b"    def test_one(self)", b"    def check_one(self)"))
        # A TestCase from another module is not unittest's, whatever its name.
        self.assert_refused("no unittest.TestCase subclass with a test method", RULE_GOOD_PY.replace(
            b"import unittest\n", b"import unittest\nimport helpers\n").replace(
            b"class WidgetTests(unittest.TestCase):", b"class WidgetTests(helpers.TestCase):"))
        # The script entry point runs the tests and nothing else, whichever way the guard is written.
        for entry in (b"    import shutil\n    shutil.rmtree('build')\n", b"    main()\n",
                      b"    unittest.main()\nelse:\n    pass\n"):
            with self.subTest(entry=entry):
                self.assert_refused("entry point does more than run unittest.main()",
                                    RULE_GOOD_PY.replace(b"    unittest.main()\n", entry))
        self.assert_refused("entry point does more than run unittest.main()", RULE_GOOD_PY.replace(
            b'if __name__ == "__main__":\n    unittest.main()\n', b'if "__main__" == __name__:\n    print("cli")\n'))
        # Module-level code other than definitions, imports and sys.path set-up.
        for body, reason in (
            (b"print('tool running')\n", "runs a statement at import time"),
            (b"if True:\n    print('cli')\n", "runs a If statement at import time"),
            (b"for _ in range(1):\n    pass\n", "runs a For statement at import time"),
            (b"with open('x') as handle:\n    pass\n", "runs a With statement at import time"),
            (b"def main():\n    print('cli')\n\n\n_ = main()\n", "calls a function it defines"),
            (b"_ = print('cli')\n", "calls a function it defines, a lambda, or a call that prints"),
            (b"_ = (lambda: 1)()\n", "calls a function it defines, a lambda"),
            (b"import subprocess\n_ = subprocess.run(['x'])\n", "runs code or exits"),
            (b"import os\nos.environ['X'] = '1'\n", "assigns to something other than a plain name"),
            (b"try:\n    print('x')\nexcept ImportError:\n    pass\n", "try block does more than import"),
            # Code a definition or a class statement runs when it is made (review at ea77dae5f, U2).
            (b"class Tool:\n    print('cli')\n", "a class body runs a Expr statement"),
            (b"class Tool:\n    if True:\n        pass\n", "a class body runs a If statement"),
            (b"class Tool:\n    X = print('cli')\n", "a call that prints"),
            (b"def main():\n    return 1\n\n\nclass Tool:\n    X = main()\n", "calls a function it defines"),
            (b"@print\ndef f():\n    pass\n", "a call that prints"),
            (b"def main():\n    return 1\n\n\n@main()\ndef f():\n    pass\n", "calls a function it defines"),
            (b"def f(x=print('cli')):\n    pass\n", "a call that prints"),
            (b"def f(*, x=exec('1')):\n    pass\n", "a call that prints"),
            (b"def f(x: print('cli')):\n    pass\n", "a call that prints"),
            (b"def main():\n    return object\n\n\nclass Tool(main()):\n    pass\n", "calls a function it defines"),
            (b"class Tool(metaclass=print('x')):\n    pass\n", "a call that prints"),
            (b"import builtins\nRUN = getattr(builtins, 'ex' + 'ec')\n", "a call that prints"),
            (b"_ = setattr(unittest, 'main', print)\n", "a call that prints"),
            (b"def main():\n    return '.'\n\n\nsys.path.insert(0, main())\n", "calls a function it defines"),
            (b"from os.path import *\n", "imports * from another module"),
            (b"def main(*a):\n    return type(*a)\n\n\nclass Tool(metaclass=main):\n    pass\n", "calls a function it defines"),
            (b"def main():\n    return 1\n\n\ng = main\nX = g()\n", "calls a function it defines"),
            (b"run = print\nX = run('cli')\n", "calls a function it defines"),
            (b"def main():\n    return '.'\n\n\nif main() not in sys.path:\n    sys.path.insert(0, '.')\n",
             "runs a If statement at import time"),
            (b"class Patch:\n    globals()['unittest'] = None\n", "a class body assigns to something other than a plain name"),
        ):
            with self.subTest(body=body):
                self.assert_refused(reason, _rule_tail(body))
        self.assert_refused("entry point does more than run unittest.main()", RULE_GOOD_PY.replace(
            b"    unittest.main()\n", b"    import os\n    unittest.main()\n"))
        self.assert_refused("entry point does more than run unittest.main()", RULE_GOOD_PY.replace(
            b"    unittest.main()\n", b"    unittest.main(argv=[print('x')])\n"))
        # unittest itself cannot be swapped for something else.
        for body, reason in (
            (b"unittest.main = print\n", "assigns to unittest.main"),
            (b"import json as unittest\n", "binds the name unittest"),
            (b"from tools import TestCase\n", "binds TestCase"),
            (b"def unittest():\n    pass\n", "defines its own unittest"),
            (b"def f(unittest):\n    return unittest\n", "binds unittest as a parameter"),
        ):
            with self.subTest(body=body):
                self.assert_refused(reason, _rule_tail(body))
        self.assert_refused("does not parse", RULE_GOOD_PY + b"def (:\n")

    def test_a_test_another_file_names_is_not_admitted(self) -> None:
        """Any mention outside tests, documents and the controls: an import in any form, a string, a run."""
        users = {
            "tools/build_helper.py": (
                b"from test_widget_rule import WidgetTests\n", b"import tools.test_widget_rule\n",
                b"from tools import test_widget_rule\n", b"from .test_widget_rule import WidgetTests\n",
                b"from . import test_widget_rule\n", b"import os, test_widget_rule\n",
                b"mod = __import__('test_widget_rule')\n", b"mod = importlib.import_module('tools.test_widget_rule')\n",
                b"runpy.run_path('tools/test_widget_rule.py')\n",
                b"NAME = 'test_widget_\\\nrule'\n",
            ),
            "Makefile": (b"widget:\n\tpython tools/test_widget_rule.py\n",),
            ".github/workflows/ci.yml": (b"      - run: python -m unittest tools.test_widget_rule\n",),
            "src/core/widget.c": (b'int f(void) { return system("python tools/test_widget_rule.py"); }\n',),
            "docs/inventory.json": (b'{"test": "test_widget_rule"}\n',),
            # A build file that ends in .txt is not a document (review of #3263 at ea77dae5f, B1).
            "CMakeLists.txt": (b"add_custom_target(zz ALL COMMAND python tools/test_widget_rule.py)\n",),
            "docs/CMakeLists.txt": (b"add_custom_target(zz ALL COMMAND python tools/test_widget_rule.py)\n",),
            "tools/requirements-zz.txt": (b"-r test_widget_rule\n",),
            # A case-insensitive file system opens tools/Test_Widget_Rule.py as the covered file.
            "tools/zz_case.py": (b"runpy.run_path('tools/Test_Widget_Rule.py')\n",),
            "mk/zz.mk": (b"zz:\n\tpython tools/TEST_WIDGET_RULE.py\n",),
            # UTF-16 text naming it.
            "tools/zz_wide.py": ("import test_widget_rule\n".encode("utf-16"),),
        }
        for user, contents in users.items():
            for content in contents:
                with self.subTest(user=user, content=content):
                    self.assert_refused(f"{user} names it", RULE_GOOD_PY, {user: content})
        # Documents may name it: Markdown and reStructuredText anywhere, plain text under docs/.
        for document in ("README.md", "docs/TESTS.rst", "docs/notes.txt"):
            with self.subTest(document=document):
                self.assertIsNone(self.refusal(self.PY, RULE_GOOD_PY, {document: b"see tools/test_widget_rule.py\n"}))

    def test_a_test_with_a_third_party_notice_or_origin_is_not_admitted(self) -> None:
        header_cases = {
            "MIT header": _rule_py(header=b"# SPDX-License-Identifier: MIT\n# Copyright (C) 2026 the Nakagawa Recomp authors\n"),
            "GPL-2.0 header": _rule_py(header=b"# SPDX-License-Identifier: GPL-2.0-or-later\n"
                                              b"# Copyright (C) 2026 the Nakagawa Recomp authors\n"),
            "inherited copyright": _rule_py(header=b"# SPDX-License-Identifier: GPL-3.0-or-later\n"
                                                   b"# Copyright (C) 2025-2026 the psp-recomp authors\n"),
            "no header": RULE_GOOD_PY[RULE_GOOD_PY.index(b"\n\n") + 2:],
            "year in other digits": RULE_GOOD_PY.replace(b"2026", "20٢٦".encode("utf-8")),
        }
        for label, raw in header_cases.items():
            with self.subTest(case=label):
                self.assert_refused("does not open with the project's own", raw)
        notice_cases = {
            "second copyright": b"# Copyright (c) 2019 Some Other Project\n",
            "second licence": b"# SPDX-License-Identifier: BSD-2-Clause\n",
            "licence text": b"# Permission is hereby granted, free of charge, to any person\n",
            "licence text over lines": b"# Permission is hereby\n# granted, free of charge\n",
            "licensed under": b"# Licensed under the Apache License, Version 2.0\n",
            "licence names": b"# MIT License.\n",
            "licence identifier": b"# Apache-2.0\n",
            "BSD clause": b"# BSD-3-Clause\n",
            "(C) owner": b"# (C) Sony Computer Entertainment\n",
            "author line": b"# Author: Someone Else\n",
            "ported": b"# Ported from the upstream emulator's test suite.\n",
            "ported over two lines": b"# This file was ported\n# from PPSSPP.\n",
            "translated": b"# Translated directly from upstream/tests/cpu.cpp\n",
            "based on": b"# Based on PPSSPP's unittest/TestKirk.cpp\n",
            "derived from": b"# Derived from JPCSP\n",
            "taken from": b"# taken from FFmpeg\n",
            "borrowed from": b"# borrowed from Mesa\n",
            "a port of": b"# A port of the upstream test\n",
            # Review of #3263 at ea77dae5f, U3.
            "lower-case based on a project": b"# based on ppsspp's tests\n",
            "from a project": b"# From PPSSPP (Core/HLE/sceKernel.cpp)\n",
            "same cases as a project's": b"# Same cases as JPCSP KirkTest.java\n",
            "original URL": b"# Original: https://example.invalid/upstream/test.py\n",
            "(c) without a year": b"# (c) Sony Computer Entertainment\n",
            "written by": b"# Written by Someone Else\n",
            "@author": b'"""Widget tests.\n\n@author someone\n"""\n',
        }
        for label, body in notice_cases.items():
            with self.subTest(case=label):
                self.assert_refused("further notice, licence name or origin wording", _rule_py(body))
        # Ordinary English stays admitted: "based on the size", "a port number", "(c) is".
        self.assertIsNone(self.refusal(self.PY, _rule_py(b"# The limit is based on the size of a port number.\n")))
        self.assertIsNone(self.refusal(self.PY, _rule_py(b"# The file written by the tool, read from the cache.\n")))

    def test_binary_large_hidden_and_encoded_content_is_not_admitted(self) -> None:
        reasons = {
            "NUL byte": (_rule_py(b"DATA = '\x00'\n"), "U+0000"),
            "not UTF-8": (_rule_py(b"DATA = '\xff\xfe'\n"), "not UTF-8"),
            "CRLF": (RULE_GOOD_PY.replace(b"\n", b"\r\n"), "U+000D"),
            "byte-order mark": (b"\xef\xbb\xbf" + RULE_GOOD_PY, "U+FEFF"),
            "bidi override": (_rule_py("# ‮ hidden\n".encode("utf-8")), "U+202E"),
            "zero-width space": (_rule_py("# ​\n".encode("utf-8")), "U+200B"),
            "form feed": (_rule_py(b"# \x0c\n"), "U+000C"),
            "no-break space": (_rule_py("# Copyright notice\n".encode("utf-8")), "U+00A0"),
            "escape": (_rule_py(b"# \x1b\n"), "U+001B"),
            "oversized": (_rule_py(b"# " + b"a b " * (provenance_ledger.TEST_RULE_MAX_BYTES // 4) + b"\n"), "larger than"),
            "base64 run": (_rule_py(b"BLOB = '" + b"QUJD" * 60 + b"'\n"), "base64 or hex run"),
            "hex escapes": (_rule_py(b"BLOB = b'" + b"\\x01" * 130 + b"'\n"), "character escapes"),
            "octal escapes": (_rule_py(b"BLOB = b'" + b"\\001" * 130 + b"'\n"), "character escapes"),
            "unicode escapes": (_rule_py(b"BLOB = '" + b"\\u0001" * 130 + b"'\n"), "character escapes"),
            "byte list": (_rule_py(b"BLOB = bytes([" + b"0x01, " * 260 + b"])\n"), "list of"),
            "decimal list": (_rule_py(b"BLOB = bytes([" + b"7, " * 260 + b"])\n"), "list of"),
            "list broken by comments": (_rule_py(b"BLOB = bytes([\n" + (b"7, " * 200 + b"# row\n") * 3 + b"])\n"),
                                        "list of"),
            "long token": (_rule_py(b"BLOB = '" + b"~!" * 210 + b"'\n"), "no whitespace"),
            "chunked base64": (_rule_py(b"BLOB = (\n" + b"    'aGVsbG8gd29ybGQ1MjM0NTY3ODkwYWJjZGVmZ2hpamtsbW5vcHFyc3R1dnd4eXo='\n" * 200 + b")\n"),
                               "add up to"),
            "spaced hex": (_rule_py(b"BLOB = bytes.fromhex('" + b"0a1b2c3d4e5f60718293a4b5c6d7e8f9 " * 300 + b"')\n"),
                           "add up to"),
            # Letters alone carry data too (a base52 or similar alphabet): long runs of them count.
            "letters-only chunks": (_rule_py(b"BLOB = (\n" + b"    'QWxhZGRpbjpvcGVuIHNlcXFtZQKxyzZpqRstUvWabcdeFGHijkLMNOP'\n" * 300
                                             + b")\n"), "add up to"),
        }
        for label, (raw, reason) in reasons.items():
            with self.subTest(case=label):
                self.assert_refused(reason, raw)
        # A short digest or a few short lists stay within the budget.
        self.assertIsNone(self.refusal(self.PY, _rule_py(
            b"DIGEST = '" + b"0123456789abcdef" * 4 + b"'\nVALUES = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17]\n")))

    def test_high_risk_names_take_the_per_path_route(self) -> None:
        for path in ("tools/test_kirk_engine.py", "tools/test_pgd_widget.py", "tools/test_secret_store.py",
                     "tools/test_memstick_layout.py", "tools/test_monkey.py"):
            with self.subTest(path=path):
                self.assertIn("never adds on its own", self.refusal(path, RULE_GOOD_PY) or "")
                self.assertFalse(provenance_ledger.is_rule_test_path(path))

    def test_the_rule_evidence_says_what_was_checked_and_a_record_still_wins(self) -> None:
        classification, evidence = provenance_ledger._class_for(self.PY, None, {self.PY: RULE_GOOD_PY})
        self.assertEqual((classification, evidence), ("synthetic_fixture", provenance_ledger.TEST_RULE_EVIDENCE))
        self.assertNotIn("record_id", evidence)
        self.assertNotIn("path-reviewed", evidence["statement"])
        # Bytes the rule refuses, or no bytes at all, give the census evidence: the rule's is
        # never claimed for a file the rule did not admit.
        for blobs in (None, {self.PY: b"x = 1\n"}, {self.PY: RULE_GOOD_PY, "tools/user.py": b"import test_widget_rule\n"}):
            with self.subTest(blobs=blobs):
                self.assertEqual(provenance_ledger._class_for(self.PY, None, blobs)[1]["source"],
                                 "path-reviewed fixture/test census")
        record = {"id": "widget-derived", "classification": "derived-translated", "upstream": "u",
                  "upstream_license": "GPL-2.0-or-later", "evidence_tier": "S"}
        self.assertEqual(provenance_ledger._class_for(self.PY, record)[0], "upstream_derived")
        # Paths outside the rule keep their class and evidence: fixtures, nested and native tests.
        for path in ("tests/fixtures/widget/data.json", "tests/unit/test_widget.py", "tests/native/test_widget.c"):
            with self.subTest(path=path):
                self.assertEqual(provenance_ledger._class_for(path, None)[1]["source"],
                                 "path-reviewed fixture/test census")
        self.assertEqual(provenance_ledger._class_for("tests/native/widget_selftest.c", None)[0], "unresolved")

    def _split(self, base: dict, candidate: dict, base_blobs: dict, candidate_blobs: dict):
        def disposition(policy):
            def resolve(path: str) -> str:
                if path in policy.get("exclude_paths", []):
                    return "excluded"
                return "included" if path in policy["include_paths"] else "unclassified"
            return resolve

        return provenance_ledger.split_rule_test_files(
            base, candidate, base_blobs=base_blobs, candidate_blobs=candidate_blobs,
            base_disposition=disposition(base), candidate_disposition=disposition(candidate),
        )

    @staticmethod
    def _ledger(rule: list[str], recorded: list[str]) -> bytes:
        entries = [{"path": path, "classification": "synthetic_fixture",
                    "evidence": dict(provenance_ledger.TEST_RULE_EVIDENCE)} for path in rule]
        entries += [{"path": path, "classification": "project_authored_attested",
                     "evidence": {"source": "docs/provenance/IMPLEMENTATION_PROVENANCE.json", "record_id": "r"}}
                    for path in recorded]
        return json.dumps({"entries": entries}).encode("utf-8")

    def test_the_profile_split_takes_out_only_what_the_rule_admits(self) -> None:
        ledger = "assets/public_provenance_ledger.json"
        base = {"name": "p", "exclude_paths": ["tools/test_excluded_rule.py"],
                "include_paths": ["a.md", "tools/test_gone.py", "tools/test_recorded_gone.py"]}
        candidate = dict(base, include_paths=sorted([
            "a.md", "docs/new.md", self.PY, "tools/test_bad_rule.py", "tools/test_excluded_rule.py",
        ]))
        blobs = {"a.md": b"a", "docs/new.md": b"n", self.PY: RULE_GOOD_PY,
                 "tools/test_bad_rule.py": b"def run():\n    pass\n", "tools/test_excluded_rule.py": RULE_GOOD_PY}
        base_blobs = {"a.md": b"a", "tools/test_gone.py": RULE_GOOD_PY, "tools/test_recorded_gone.py": RULE_GOOD_PY,
                      ledger: self._ledger(["tools/test_gone.py"], ["tools/test_recorded_gone.py"])}
        residual, added, removed = self._split(base, candidate, base_blobs, blobs)
        self.assertEqual((added, removed), ([self.PY], ["tools/test_gone.py"]))
        # What is left still needs an authority: the other new file, the refused test, the
        # excluded one, and the removal of a test with a path-specific record (still dropped).
        self.assertEqual(residual["include_paths"], sorted([
            "a.md", "docs/new.md", "tools/test_bad_rule.py", "tools/test_excluded_rule.py", "tools/test_gone.py",
        ]))
        self.assertNotEqual(residual["include_paths"], base["include_paths"])

    def test_each_split_condition_withholds_the_rule_on_its_own(self) -> None:
        """One case per condition of ``split_rule_test_files``, the rest held true."""
        ledger = "assets/public_provenance_ledger.json"
        include = {"name": "p", "include_paths": ["a.md"]}
        with_test = dict(include, include_paths=["a.md", self.PY])
        good = {"a.md": b"a", self.PY: RULE_GOOD_PY}
        self.assertEqual(self._split(include, with_test, {"a.md": b"a"}, good)[1], [self.PY])
        # Not new to the base tree: a tracked file the base left unpublished.
        self.assertEqual(self._split(include, with_test, good, good)[1], [])
        # The base profile already classifies it (excluded), and the candidate moves it out of the exclusion.
        excluded = dict(include, exclude_paths=[self.PY])
        self.assertEqual(self._split(excluded, with_test, {"a.md": b"a"}, good)[1], [])
        # The candidate profile does not include it (it lists it but also excludes it).
        self.assertEqual(self._split(include, dict(with_test, exclude_paths=[self.PY]), {"a.md": b"a"}, good)[1], [])
        # The rule refuses its bytes.
        self.assertEqual(self._split(include, with_test, {"a.md": b"a"}, {**good, self.PY: b"x = 1\n"})[1], [])
        # Removal: listed under the rule, gone from the tree, unclassified by the candidate.
        base_blobs = {**good, ledger: self._ledger([self.PY], [])}
        self.assertEqual(self._split(with_test, include, base_blobs, {"a.md": b"a"})[2], [self.PY])
        self.assertEqual(self._split(with_test, include, base_blobs, good)[2], [], "the file is still there")
        self.assertEqual(self._split(with_test, include, {**good, ledger: self._ledger([], [self.PY])},
                                     {"a.md": b"a"})[2], [], "it has a path-specific record")
        self.assertEqual(self._split(with_test, dict(include, exclude_paths=[self.PY]), base_blobs,
                                     {"a.md": b"a"})[2], [], "the candidate excludes it")

    def test_review_bypass_rows_are_refused(self) -> None:
        """The rows the review of #3263 at 960b8b791 found accepted, each now refused."""
        impl = _rule_tail(b"def decode_iso(path):\n    return open(path, 'rb').read()\n\n\n")
        rows = {
            "tool: from tools import": (impl, {"tools/zz_tool.py": b"from tools import test_widget_rule\n"}),
            "tool: relative import": (impl, {"tools/zz_tool.py": b"from .test_widget_rule import decode_iso\n"}),
            "tool: __import__": (impl, {"tools/zz_tool.py": b"m = __import__('test_widget_rule')\n"}),
            "Makefile runs it": (impl, {"Makefile": b"zz:\n\tpython tools/test_widget_rule.py\n"}),
            "module-level code": (_rule_tail(b"import sys as _s\nprint('tool running', _s.argv)\n"), {}),
            "nested guard": (_rule_tail(b"if True:\n    if __name__ == '__main__':\n        print(1)\n"), {}),
            "rebound unittest.main": (_rule_tail(b"def cli():\n    print('cli')\n\n\nunittest.main = cli\n"), {}),
            "base85": (_rule_py(b"D = '" + b"Vr8Z~a{0!" * 60 + b"'\n"), {}),
            "zero-width": (_rule_py("# ​\n".encode("utf-8")), {}),
        }
        for label, (raw, others) in rows.items():
            with self.subTest(row=label):
                self.assertIsNotNone(self.refusal(self.PY, raw, others))

    def test_no_upstream_derived_test_of_this_tree_would_be_admitted(self) -> None:
        """Every test the trusted record calls derived or third-party is refused by the rule.

        This runs the rule over the live tree: a derived test that passed it would be the hole
        the rule must not have. It also shows the rule still covers a share of the project's
        own tests (92 of 263 when the rule was written)."""
        ledger = json.loads((ROOT / "assets" / "public_provenance_ledger.json").read_text(encoding="utf-8"))
        blobs: dict[str, bytes] = {}
        tracked = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT,
                                 capture_output=True, check=True).stdout.decode("utf-8").split("\0")
        for path in filter(None, tracked):
            if (ROOT / path).is_file():
                blobs[path] = (ROOT / path).read_bytes()
        shaped = [entry for entry in ledger["entries"]
                  if provenance_ledger.is_rule_test_path(entry["path"]) and entry["path"] in blobs]
        derived = [entry["path"] for entry in shaped if entry["classification"] == "upstream_derived"]
        self.assertTrue(derived, "the live tree carries derived tests to check against")
        for path in derived:
            with self.subTest(path=path):
                self.assertIsNotNone(provenance_ledger.rule_refusal_for_test_file(path, blobs))
        authored = [entry["path"] for entry in shaped if entry["classification"] == "project_authored_attested"]
        admitted = [path for path in authored if provenance_ledger.rule_admits_test_file(path, blobs)]
        self.assertGreater(len(admitted), len(authored) // 5)
        # Every test published under the rule still passes it here.
        for entry in shaped:
            if entry["evidence"].get("source") == provenance_ledger.TEST_RULE_EVIDENCE["source"]:
                with self.subTest(rule_entry=entry["path"]):
                    self.assertIsNone(provenance_ledger.rule_refusal_for_test_file(entry["path"], blobs))


#: A page the documentation class rule admits: headings, a table, fenced code with '>' lines,
#: a bold-labelled note, a GitHub alert, links, a placeholder in angle brackets, a SHA-256.
RULE_GOOD_MD = (
    "# Widget guide\n"
    "\n"
    "> **Status:** current. This page describes the development version.\n"
    "> It keeps the note going on a second line.\n"
    "\n"
    "> [!NOTE]\n"
    "> The widget runs offline.\n"
    "\n"
    "Run the [setup](SETUP.md) steps first, then pass `--link <link>` and `<frame>` as below:\n"
    "\n"
    "```sh\n"
    "> python tools/widget.py --check\n"
    "```\n"
    "\n"
    "| Step | Result |\n"
    "| --- | --- |\n"
    "| build | 0f343b0931126a20f133d67c2b018a3b2d6e5c9b8e1f0a7c4d3b2a19f8e7d6c5 |\n"
    "\n"
    "Emoji and accents are fine: café 🙂.\n"
).encode("utf-8")


class DeclarationRuleTests(unittest.TestCase):
    """Synthetic examples for the owner's decision on #5197 and the limits in #3565."""

    FORM = ".github/ISSUE_TEMPLATE/widget_report.yml"
    TITLE = "assets/titles/TEST00001.json"
    ACE = "assets/enhancements/test00001-widget.json"
    FORM_BYTES = (
        b"name: Widget\ndescription: Report a problem\nlabels:\n  - bug\nbody:\n"
        b"  - type: markdown\n    attributes:\n      value: |\n"
        b"        See [issues](https://github.com/Jstar269/Nakagawa-Recomp/issues).\n"
        b"  - type: input\n    attributes:\n      label: Version\n"
    )
    TITLE_BYTES = json.dumps({
        "schema_version": 1, "id": "widget", "display_name": "Widget", "kind": "retail",
        "disc": {"id": "TEST00001", "region": "NA", "revision_policy": "exact-disc-id"},
        "executable": {"base": 0, "entry": 0, "bss_metadata_source": "elf", "extra_executable_spans": []},
        "modules": [], "filesystem": {"data_root": "", "memory_stick_root": "build/widget", "device_prefixes": []},
        "hle_profile": "widget", "feature_requirements": [], "verification_profile": "widget",
    }).encode()
    ACE_BYTES = json.dumps({
        "schema_version": 1, "id": "widget", "display_name": "Widget", "version": "1.0.0",
        "category": "guest_memory_code_hook", "target_title_id": "widget", "game_version": "1.00",
        "executable_sha256": "a" * 64, "capabilities": ["widen_visibility"],
        "sites": [{"id": "toy", "function": "widget", "insn_offset": 0, "stock_digest": "b" * 64,
                   "transform": "clip_x_widen", "clip_register": "v0", "clip_offsets": [640, 448]}],
        "published_package": 1, "disc_id": "TEST00001", "disc_version": "1.00",
        "digest_scheme": "hmac-sha256-executable-key-v1", "site_map": {"widget": "0x08800000"},
    }).encode()
    FILES = {FORM: FORM_BYTES, TITLE: TITLE_BYTES, ACE: ACE_BYTES}

    def refused(self, path, data, reason, **others):
        blobs = {path: data, **others}
        self.assertFalse(provenance_ledger.rule_admits_new_file(path, blobs))
        self.assertIn(reason, provenance_ledger.rule_refusal_for_new_file(path, blobs) or "")

    def test_paths_and_bytes(self):
        for path, raw in self.FILES.items():
            with self.subTest(path=path):
                self.assertIsNone(provenance_ledger.rule_refusal_for_new_file(path, self.FILES))
                self.assertTrue(provenance_ledger.rule_admits_new_file(path, self.FILES))
                self.assertTrue(provenance_ledger.rule_admits_new_file(path, {path: raw.ljust(65536)}))
                self.assertIn("does not carry", provenance_ledger.rule_refusal_for_new_file(path, {}))
                self.refused(path, raw.ljust(65537), "65536")
                self.refused(path, raw + b"\xff", "UTF-8")
                self.refused(path, raw, "collides", **{path.upper(): raw})
                self.refused(path.replace("/", "/sub/", 1), raw, "path")
        for name in ("config", "Report", "two__words", "issue-form", "secret"):
            self.refused(self.FORM.replace("widget_report", name), self.FORM_BYTES, "name")
        self.refused("assets/titles/TEST00002.json", self.TITLE_BYTES, "disc")
        self.refused("assets/titles/widget.json", self.TITLE_BYTES, "name")
        self.refused("assets/titles/TEST00001", self.TITLE_BYTES, "name")
        self.refused("assets/enhancements/other.json", self.ACE_BYTES, "name")
        self.refused("assets/enhancements/test00002-widget.json", self.ACE_BYTES, "disc")

    def test_issue_form(self):
        path = ".github/ISSUE_TEMPLATE/test_report.yml"
        self.assertEqual(provenance_ledger._class_for(path, None, {path: self.FORM_BYTES})[0],
                         "reviewed_configuration")
        for kind in (b"input", b"textarea", b"checkboxes", b"dropdown"):
            raw = self.FORM_BYTES.replace(b"input", kind).replace(b"\n  - bug", b' ["bug"]')
            self.assertTrue(provenance_ledger.rule_admits_new_file(path, {path: raw}))
        self.refused(self.FORM, b"name: Report\ndescription: Widget\nbody: missing\n", "body")
        for old, new, reason in (
            (b"Widget", b"Copyright", "notice"), (b"Widget", b"\x00", "control"),
            (b"name:", b"unknown:", "key"), (b"name:", b"name: One\nname:", "duplicate"),
            (b"type: input", b"type: script", "type"),
            (b"type: input", b"id: input", "type"), (b"label:", b" label:", "indent"),
            (b"Widget", b"&tag Widget", "YAML"), (b"Widget", b'"\\x41"', "YAML"),
            (b"Widget", b"a" * 201, "base64"), (b"Widget", b"//example.org", "link"),
            (b"Recomp/", b"Recomp-other/", "link"), (b"Recomp/", b"Recomp/../", "link"),
            (b"Widget", b'"[go](mailto:test@example.org)"', "link"),
        ):
            with self.subTest(new=new):
                self.refused(self.FORM, self.FORM_BYTES.replace(old, new), reason)

    def test_experimental_package(self):
        package = {
            "schema_version": 1, "id": "widget", "display_name": "Widget", "version": "1.0.0",
            "category": "guest_memory_code_hook", "target_title_id": "widget", "status": "experimental",
            "experimental_reason": "Widget", "executable_sha256": "a" * 64, "capabilities": ["milestone_skip"],
            "hooks": [{"symbol": "widget", "type": "pre_call"}],
            "guest_addresses": [{"address": "0x08801000", "width": 4, "access": "read", "purpose": "Widget"}],
        }
        raw = json.dumps(package).encode()
        self.assertTrue(provenance_ledger.rule_admits_new_file(self.ACE, {self.ACE: raw}))
        # The validator accepts each of these and the audit reads none of them, so the rule must refuse them:
        # patch bytes, a stock digest anyone can invert, and code or an address written into the text.
        patch = {"id": "toy", "format": "byte_ranges", "path": "PSP_GAME/USRDIR/toy.bin", "stock_size": 4,
                 "sha256": "b" * 64, "patched_sha256": "c" * 64, "ranges": [{"offset": 0, "bytes_hex": "27bdffe0"}]}
        for change, reason in (
            ({"game_version": "1.00", "sites": [], "hooks": [], "data_files": [patch],
              "capabilities": ["disc_file_patch"]}, "file patches"),
            ({"game_version": "1.00", "sites": json.loads(self.ACE_BYTES)["sites"],
              "capabilities": ["widen_visibility"]}, "sites"),
            ({"experimental_reason": "Writes 27bdffe0 there"}, "instruction"),
            ({"guest_addresses": [{**package["guest_addresses"][0], "purpose": "At 0x08801000"}]}, "address"),
        ):
            with self.subTest(change=change):
                enhancement_package.validate_package({**package, **change})
                self.refused(self.ACE, json.dumps({**package, **change}).encode(), reason)

    def test_declaration_schema_constraints(self):
        from json_schema_subset import DeclarationValidator, SchemaViolation

        for schema, value in (({"oneOf": [True, True]}, 1), ({"anyOf": [False]}, 1),
                              ({"contains": {"const": 1}}, [2]), ({"multipleOf": 4}, 3),
                              ({"dependentRequired": {"a": ["b"]}}, {"a": 1})):
            with self.subTest(schema=schema), self.assertRaises(SchemaViolation):
                DeclarationValidator(schema).validate(value)

    def test_json_checks_use_the_trusted_checkout(self):
        for path, name in ((self.TITLE, "title_manifest"), (self.ACE, "enhancement_package")):
            raw = self.FILES[path]
            fake = {f"assets/{name}.schema.json": b"{}", f"tools/{name}.py": b"raise AssertionError"}
            with self.subTest(path=path):
                self.refused(path, b'{"id":"widget",' + raw[1:], "duplicate")
                self.refused(path, b'{"extra":1,' + raw[1:], "schema", **fake)
                self.refused(path, raw.replace(b"Widget", b"a " * 257), "512")
                self.refused(path, raw.replace(b"Widget", b"a" * 201), "base64")
                self.refused(path, raw.replace(b"Widget", b"a" * 200 + b"\\u0061"), "base64")
        self.refused(self.TITLE, self.TITLE_BYTES.replace(b'"base": 0', b'"load_address": 4, '
                     b'"load_address_evidence": "provisional", "base": 0'), "validator")
        self.refused(self.ACE, self.ACE_BYTES.replace(b"0x08800000", b"0x08800001"), "validator")
        self.refused(self.ACE, self.ACE_BYTES.replace(b"[640, 448]", b"[641, 448]"), "schema")
        package = json.loads(self.ACE_BYTES)
        for key in ("published_package", "disc_id", "disc_version", "digest_scheme", "site_map"):
            del package[key]
        package.update(capabilities=["disc_file_patch"], sites=[], data_files=[{
            "id": "toy", "format": "byte_ranges", "path": "PSP_GAME/USRDIR/toy.bin", "stock_size": 1,
            "sha256": "b" * 64, "patched_sha256": "c" * 64, "ranges": [{"offset": 0, "bytes_hex": "01"}],
        }])
        self.refused(self.ACE, json.dumps(package).encode(), "published")
        package["data_files"][0]["ranges"][0]["offset"] = 1
        self.refused(self.ACE, json.dumps(package).encode(), "validator")


class DocumentationClassRuleTests(unittest.TestCase):
    """The trusted documentation class rule (owner decision 2026-11-30, #3275).

    A new project-authored page needs no admission and no policy delta when the rule admits it
    from its path, its bytes and the paths around it; pages carry no header. Every case the
    rule refuses keeps the per-path route, and each refusal is pinned to its own reason, so
    removing one condition fails its case. Failing-before: ``rule_refusal_for_doc_file`` did not
    exist, and ``split_rule_test_files`` left every new page in the change an authority approves.
    """

    MD = "docs/WIDGET_GUIDE.md"

    @staticmethod
    def index(*paths: str) -> dict[str, bytes]:
        """A ``docs/README.md`` whose status table has a row for each page, as tools/lint_docs.py asks."""
        rows = "".join(f"| `{path[len('docs/'):]}` | CURRENT | A page |\n" for path in paths)
        return {"docs/README.md": ("# Documentation\n\n| Document | Status | Purpose |\n| --- | --- | --- |\n"
                                   + rows).encode("utf-8")}

    def refusal(self, path: str, raw: bytes, others: dict[str, bytes] | None = None) -> str | None:
        blobs = {**self.index(path), path: raw, **(others or {})}
        reason: str | None = provenance_ledger.rule_refusal_for_doc_file(path, blobs)
        return reason

    def assert_refused(self, reason: str, raw: bytes = RULE_GOOD_MD, others: dict[str, bytes] | None = None,
                       path: str | None = None) -> None:
        self.assertIn(reason, self.refusal(path or self.MD, raw, others) or "<admitted>")

    def test_a_project_page_is_admitted(self) -> None:
        for path in (self.MD, "docs/decisions/0008-widget-choice.md", "docs/research/WIDGET_TIMING.md",
                     "docs/widget_notes.md"):
            with self.subTest(path=path):
                self.assertTrue(provenance_ledger.is_rule_doc_path(path))
                self.assertIsNone(self.refusal(path, RULE_GOOD_MD, {"docs/SETUP.md": b"# Setup\n"}))
                self.assertTrue(provenance_ledger.rule_admits_new_file(path, {**self.index(path), path: RULE_GOOD_MD}))

    def test_only_the_allow_listed_shapes_are_covered(self) -> None:
        for path in ("docs/provenance/WIDGET.md", "docs/archive/WIDGET.md", "docs/cleanroom/WIDGET.md",
                     "docs/media/WIDGET.md", "docs/decisions/old/WIDGET.md", "docs/WIDGET.txt", "docs/WIDGET.MD",
                     "notes/WIDGET.md", "WIDGET.md", "third_party/docs/WIDGET.md", "docs/WIDGET GUIDE.md",
                     "docs/WIDGET__GUIDE.md", "docs/-WIDGET.md", "docs/WIDGET.guide.md"):
            with self.subTest(path=path):
                self.assertFalse(provenance_ledger.is_rule_doc_path(path))
                self.assert_refused("the path is not docs/<name>.md", path=path)

    def test_excluded_and_high_risk_names_are_refused(self) -> None:
        for path in ("docs/PROVENANCE.md", "docs/credits.md", "docs/decisions/LICENSE.md", "docs/Notice.md",
                     "docs/COPYING.md", "docs/AUTHORS.md"):
            with self.subTest(path=path):
                self.assertFalse(provenance_ledger.is_rule_doc_path(path))
                self.assert_refused("the name states provenance or licence terms", path=path)
        for path in ("docs/KEY_TABLES.md", "docs/PGF_NOTES.md", "docs/ORACLE_GUIDE.md", "docs/research/MEMSTICK.md",
                     "docs/TOKEN_FLOW.md"):
            with self.subTest(path=path):
                self.assertFalse(provenance_ledger.is_rule_doc_path(path))
                self.assert_refused("policy_sync.py --apply never adds", path=path)

    def test_a_missing_file_and_a_case_twin_are_refused(self) -> None:
        self.assertIn("does not carry the file",
                      provenance_ledger.rule_refusal_for_doc_file(self.MD, {"docs/OTHER.md": RULE_GOOD_MD}) or "")
        self.assert_refused("collides with it under case and Unicode folding", others={"docs/widget_guide.md": b"x"})

    def test_a_page_the_index_does_not_list_is_refused(self) -> None:
        """tools/lint_docs.py asks every page for a row in docs/README.md's status table; the rule
        reads the same rows, so a page with no row, or a row only in prose, is not covered."""
        unlisted = "has no row for the page in its document status table"
        self.assertIn(unlisted, provenance_ledger.rule_refusal_for_doc_file(self.MD, {self.MD: RULE_GOOD_MD}) or "")
        self.assert_refused(unlisted, others=self.index("docs/OTHER.md"))
        self.assert_refused(unlisted, others={"docs/README.md": b"See `WIDGET_GUIDE.md` for the widget.\n"})
        self.assert_refused(unlisted, others={"docs/README.md": b"| `WIDGET_GUIDE.md` |\n\xff"})
        self.assertIsNone(self.refusal("docs/research/WIDGET_TIMING.md", RULE_GOOD_MD))
        self.assert_refused(unlisted, path="docs/research/WIDGET_TIMING.md",
                            others=self.index("docs/WIDGET_TIMING.md"))

    def test_each_byte_condition_refuses_on_its_own(self) -> None:
        rows = {
            "larger than": b"a" * (provenance_ledger.DOC_RULE_MAX_BYTES + 1),
            "not UTF-8 text": RULE_GOOD_MD + b"\xff\n",
            "U+000D": RULE_GOOD_MD.replace(b"\n", b"\r\n"),
            "U+0000": RULE_GOOD_MD + b"\x00",
            "U+FEFF": "\ufeff".encode("utf-8") + RULE_GOOD_MD,
            "U+00A0": RULE_GOOD_MD + "a\u00a0b\n".encode("utf-8"),
            "U+200B": RULE_GOOD_MD + "a\u200bb\n".encode("utf-8"),
            "U+202E": RULE_GOOD_MD + "a\u202eb\n".encode("utf-8"),
        }
        for reason, raw in rows.items():
            with self.subTest(reason=reason):
                self.assert_refused(reason, raw)

    def test_notices_origin_and_quotation_wording_are_refused(self) -> None:
        rows = [
            "Copyright 2019 Another Project",
            "SPDX-License-Identifier: MIT",
            "Licensed under the terms below.",
            "This text is released under the MIT License.",
            "All rights reserved.",
            "Ported from PPSSPP's documentation.",
            "Adapted from Widget Docs.",
            "These rows are based on JPCSP.",
            "Quoted from the vendor manual.",
            "Reproduced verbatim from the SDK readme.",
            "Author: Someone Else",
        ]
        for line in rows:
            with self.subTest(line=line):
                self.assert_refused("notice, licence name, origin or quotation wording",
                                    RULE_GOOD_MD + line.encode("utf-8") + b"\n")

    def test_inlined_data_html_and_quoted_blocks_are_refused(self) -> None:
        rows = {
            "inlines data": "![logo](data:image/png;base64,AAAA)",
            "active HTML element ('<script>')": "<script>run()</script>",
            "active HTML element ('<iframe ')": '<iframe src="https://example.com/"></iframe>',
            "active HTML element ('<svg>')": "<svg><circle r=\"1\"/></svg>",
            "active HTML element ('<meta ": '<meta http-equiv="refresh" content="0">',
            "active HTML element ('<img ": '<img src="a.png" onerror="run()">',
            "opens a quoted block": "Another project's manual says:\n\n> The widget must be reset first.",
            "base64 or hex run": "Data: " + "QUJD" * 60,
            "400 or more characters with no whitespace": "a-" * 201,
        }
        for reason, text in rows.items():
            with self.subTest(reason=reason):
                self.assert_refused(reason, RULE_GOOD_MD + text.encode("utf-8") + b"\n")
        # A quoted block inside fenced code, a note and an alert are the page's own.
        fenced = b"~~~\n> quoted inside code\n~~~\n\n> **Note:** ours.\n\n> [!WARNING]\n> Ours too.\n"
        self.assertIsNone(self.refusal(self.MD, RULE_GOOD_MD + fenced))
        # An unterminated fence keeps the rest of the page code.
        self.assertIsNone(self.refusal(self.MD, RULE_GOOD_MD + b"```\n> quoted\n"))

    def test_the_profile_split_takes_out_only_a_new_page_the_rule_admits(self) -> None:
        """One case per condition of ``split_rule_test_files`` for a page, the rest held true."""
        helper = TestFileClassRuleTests()
        include = {"name": "p", "include_paths": ["a.md"]}
        with_page = dict(include, include_paths=["a.md", self.MD])
        good = {"a.md": b"a", self.MD: RULE_GOOD_MD, **self.index(self.MD)}
        residual, added, removed = helper._split(include, with_page, {"a.md": b"a"}, good)
        self.assertEqual((added, removed, residual["include_paths"]), ([self.MD], [], ["a.md"]))
        # Not new to the base tree, already classified by the base, not included by the candidate.
        self.assertEqual(helper._split(include, with_page, good, good)[1], [])
        self.assertEqual(helper._split(dict(include, exclude_paths=[self.MD]), with_page, {"a.md": b"a"}, good)[1], [])
        self.assertEqual(helper._split(include, dict(with_page, exclude_paths=[self.MD]), {"a.md": b"a"}, good)[1], [])
        # The rule refuses its bytes, or the index does not list it.
        refused = {**good, self.MD: RULE_GOOD_MD + b"Copyright 2019 Another Project\n"}
        self.assertEqual(helper._split(include, with_page, {"a.md": b"a"}, refused)[1], [])
        self.assertEqual(helper._split(include, with_page, {"a.md": b"a"}, {**good, **self.index()})[1], [])
        # A removed page is never the rule's, whatever the ledger says: its removal needs an authority.
        ledger = {"assets/public_provenance_ledger.json": json.dumps({"entries": [
            {"path": self.MD, "classification": "reviewed_documentation",
             "evidence": {"source": "public documentation review"}}]}).encode("utf-8")}
        residual, added, removed = helper._split(with_page, include, {**good, **ledger}, {"a.md": b"a"})
        self.assertEqual((added, removed, residual["include_paths"]), ([], [], ["a.md"]))
        self.assertNotEqual(residual["include_paths"], with_page["include_paths"])
        # A page takes the class and evidence every page takes; the rule adds no evidence of its own.
        self.assertEqual(provenance_ledger._class_for(self.MD, None, good),
                         provenance_ledger._class_for("docs/SETUP.md", None))

    def test_the_rule_covers_a_share_of_the_live_pages_and_no_provenance_page(self) -> None:
        """Run the rule over the live tree's pages: it admits a share of the plain ones (36 of the
        63 pages of its shape when it was written) and refuses every page that discusses licences
        or code origins in the words its screen reads."""
        tracked = subprocess.run(["git", "ls-files", "-z", "docs"], cwd=ROOT,
                                 capture_output=True, check=True).stdout.decode("utf-8").split("\0")
        blobs = {path: (ROOT / path).read_bytes() for path in filter(None, tracked) if (ROOT / path).is_file()}
        shaped = [path for path in blobs if provenance_ledger.is_rule_doc_path(path)]
        admitted = [path for path in shaped if provenance_ledger.rule_admits_doc_file(path, blobs)]
        self.assertGreater(len(admitted), len(shaped) // 4)
        self.assertFalse([path for path in blobs if path.startswith("docs/provenance/")
                          and provenance_ledger.is_rule_doc_path(path)])
        for path in ("docs/DCO_POLICY.md", "docs/FORKING.md", "docs/PUBLICATION_READINESS.md"):
            if path in blobs:
                with self.subTest(path=path):
                    self.assertIsNotNone(provenance_ledger.rule_refusal_for_doc_file(path, blobs))
