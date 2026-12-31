# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Exact-incident regression against preserved private evidence.

This asserts the hardened gate rejects **every one** of the fifteen incident paths
in the real 2026-08-11 tree, not a synthetic reconstruction of it. Fourteen are
excluded by the policy. The fifteenth, ``src/rt/pgd.c``, is the name of the public
disc PGD reader since 2026-12-17, so the incident's file there is refused by its
bytes instead. The permanent,
self-contained equivalent is ``test_publication_policy_gate.py``; this module adds
the one thing a synthetic fixture cannot provide -- proof against the actual bytes.

The evidence is private and deliberately not referenced by any hard-coded path, so
this file leaks no local layout and can live in a public tree. Point
``NAKAGAWA_INCIDENT_TREE_TAR`` at the preserved ``git archive`` of the incident
commit to run it:

    NAKAGAWA_INCIDENT_TREE_TAR=/path/to/incident-tree-ee398561.tar \\
        python -m unittest tools.test_incident_regression_private

Without that variable every test skips, so the public suite stays green after the
public repository is replaced and the incident commit no longer exists anywhere.
When the variable is set but names no file, the class fails instead of skipping:
an explicitly requested run must not look finished when it never ran.
This test must never become the only proof the gate works.
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
AUDIT = ROOT / "tools" / "publish_audit.py"

ENV_VAR = "NAKAGAWA_INCIDENT_TREE_TAR"

#: Expected rejections. The gate must produce POLICY_EXCLUDED_PRESENT for each.
EXPECTED_EXCLUDED = (
    "font/jpn0.pgf",
    "font/kr0.pgf",
    "font/ltn0.pgf",
    "font/ltn8.pgf",
    "src/rt/pgd.h",
    "src/rt/pgf.c",
    "src/rt/pgf.h",
    "tools/pgd_decrypt.py",
    "tools/pgd_e2e_harness.c",
    "tools/pgd_test_keys.py",
    "tools/test_pgd_c.py",
    "tools/test_pgd_decrypt.py",
    "tools/test_pgd_hardening.py",
    "tools/test_pgd_malformed.py",
)

#: The incident path the policy now includes. The file the incident put there must not
#: pass as the public disc PGD reader that has the name today.
NOW_PUBLIC_PATH = "src/rt/pgd.c"


def _incident_tar() -> Path | None:
    """The archive named by the variable, or None only when the variable is unset."""
    raw = os.environ.get(ENV_VAR)
    if not raw:
        return None
    return Path(raw)


@unittest.skipIf(_incident_tar() is None, f"{ENV_VAR} not set")
class TestExactIncidentRejected(unittest.TestCase):
    """The real ee398561 tree must be rejected path-for-path."""
    _tmp: tempfile.TemporaryDirectory[str]
    candidate: Path
    result: subprocess.CompletedProcess[str]

    @classmethod
    def setUpClass(cls) -> None:
        archive_path = _incident_tar()
        if archive_path is None or not archive_path.is_file():
            raise AssertionError(f"{ENV_VAR} is set but does not name a file: {archive_path}")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.candidate = Path(cls._tmp.name) / "incident"
        cls.candidate.mkdir()
        with tarfile.open(archive_path) as archive:
            archive.extractall(cls.candidate, filter="data")
        # The policy deliberately comes from THIS repository, never from the
        # extracted tree -- which carries its own, older profile. No mode flag is
        # passed, so every assertion below is a default-mode result: no flag is
        # required to reject an excluded path.
        cls.result = subprocess.run(
            [sys.executable, str(AUDIT), "--candidate-root", str(cls.candidate)],
            cwd=ROOT, capture_output=True, text=True,
        )

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def _rejected_paths(self) -> set[str]:
        rejected = set()
        for line in self.result.stderr.splitlines():
            if line.startswith("POLICY_EXCLUDED_PRESENT:"):
                rejected.add(line.split(":", 2)[1].strip())
        return rejected

    def test_audit_fails(self):
        self.assertEqual(self.result.returncode, 1,
                         "the incident tree must fail the publication audit")

    def test_every_excluded_path_is_rejected(self):
        rejected = self._rejected_paths()
        missed = [p for p in EXPECTED_EXCLUDED if p not in rejected]
        self.assertEqual(missed, [], f"excluded paths NOT rejected: {missed}")

    def test_zero_missed_excluded_paths(self):
        """The historical result was 6 of 15 under --public-scope and 0 of 15 by default."""
        self.assertEqual(len(EXPECTED_EXCLUDED), 14)
        self.assertEqual(len(self._rejected_paths() & set(EXPECTED_EXCLUDED)), 14)

    def test_incident_pgd_backend_is_refused_by_content(self):
        """The fifteenth path: this repository's pin and reader checks refuse the incident's bytes."""
        sys.path.insert(0, str(ROOT / "tools"))
        from test_public_ci_wiring import _pgd_reader_problems

        incident = (self.candidate / NOW_PUBLIC_PATH).read_bytes()
        manifest = json.loads((ROOT / "assets" / "release_manifest.json").read_text(encoding="utf-8"))
        pins = [row["hashes"]["sha256"] for row in manifest["components"]
                if row.get("source_path") == NOW_PUBLIC_PATH]
        self.assertEqual(len(pins), 1)
        self.assertNotEqual(hashlib.sha256(incident).hexdigest(), pins[0])
        problems = _pgd_reader_problems(incident, pins[0])
        self.assertTrue(any("release_manifest.json pins" in problem for problem in problems), problems)
        # Still refused when the pin is updated to the incident's bytes without looking.
        self.assertNotEqual(_pgd_reader_problems(incident, hashlib.sha256(incident).hexdigest()), [])

    def test_stale_export_and_manifest_are_also_reported(self):
        """The incident tree carries the pre-hardening export and manifest."""
        codes = {line.split(":", 1)[0] for line in self.result.stderr.splitlines() if ":" in line}
        self.assertIn("POLICY_EXPORT_STALE", codes)
        self.assertIn("POLICY_MANIFEST_MISSING", codes)


class TestIncidentArchiveVariable(unittest.TestCase):
    """Runs without the private archive: a mistyped archive path fails, never skips."""

    def test_set_but_missing_archive_fails_the_run(self):
        with tempfile.TemporaryDirectory() as temp:
            missing = Path(temp) / "no-such-incident-tree.tar"
            env = dict(os.environ, **{ENV_VAR: str(missing)})
            result = subprocess.run(
                [sys.executable, "-m", "unittest",
                 "tools.test_incident_regression_private.TestExactIncidentRejected"],
                cwd=ROOT, env=env, capture_output=True, text=True, timeout=120,
            )
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("is set but does not name a file", result.stderr)
        self.assertNotIn("skipped", result.stderr)


if __name__ == "__main__":
    unittest.main()
