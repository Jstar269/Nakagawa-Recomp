# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import copy
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from typing import Any, ClassVar

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import pspdev_lock

LOCK_PATH = ROOT / "assets" / "upstream" / "pspdev.lock.json"
EVIDENCE_PATH = ROOT / "assets" / "upstream" / "pspdev.evidence.json"


class LockValidationTests(unittest.TestCase):
    lock: ClassVar[dict[str, Any]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.lock = json.loads(LOCK_PATH.read_text(encoding="utf-8"))

    def test_committed_lock_has_complete_local_evidence(self) -> None:
        pending = pspdev_lock.validate_lock(copy.deepcopy(self.lock))
        self.assertEqual(pending, [])
        self.assertEqual(self.lock["local_verification"]["status"], "complete")

    def test_require_local_accepts_committed_evidence(self) -> None:
        self.assertEqual(
            pspdev_lock.validate_lock(copy.deepcopy(self.lock), require_local=True),
            [],
        )

    def test_abbreviated_or_uppercase_commit_fails(self) -> None:
        for bad in ("314b208", "A" * 40):
            data = copy.deepcopy(self.lock)
            data["components"]["pspsdk"]["commit"] = bad
            with self.assertRaises(pspdev_lock.LockError):
                pspdev_lock.validate_lock(data)

    def test_distribution_commit_must_be_a_full_commit(self) -> None:
        data = copy.deepcopy(self.lock)
        data["distribution"]["commit"] = self.lock["distribution"]["commit"][:7]
        self._refused(data, "distribution.commit must be a lowercase full 40-hex commit")

    def test_moving_or_unofficial_repository_fails(self) -> None:
        data = copy.deepcopy(self.lock)
        data["components"]["pspsdk"]["repository"] = (
            "https://example.invalid/pspsdk"
        )
        with self.assertRaises(pspdev_lock.LockError) as ctx:
            pspdev_lock.validate_lock(data)
        self.assertIn("official", str(ctx.exception))

    def test_unknown_keys_fail_closed(self) -> None:
        data = copy.deepcopy(self.lock)
        data["components"]["pspsdk"]["surprise"] = True
        with self.assertRaises(pspdev_lock.LockError) as ctx:
            pspdev_lock.validate_lock(data)
        self.assertIn("unknown keys", str(ctx.exception))

    def test_every_level_rejects_an_undeclared_key(self) -> None:
        for where in ("$", "snapshot", "distribution", "local_verification"):
            with self.subTest(where=where):
                data = copy.deepcopy(self.lock)
                (data if where == "$" else data[where])["extra"] = "x"
                self._refused(data, f"{where} has unknown keys: ['extra']")

    def test_release_formats_are_strict(self) -> None:
        data = copy.deepcopy(self.lock)
        data["distribution"]["release"] = "latest"
        with self.assertRaises(pspdev_lock.LockError):
            pspdev_lock.validate_lock(data)
        data = copy.deepcopy(self.lock)
        data["components"]["psplinkusb"]["release"] = "3.2.1"
        with self.assertRaises(pspdev_lock.LockError):
            pspdev_lock.validate_lock(data)

    def test_duplicate_keys_in_json_fail(self) -> None:
        raw = LOCK_PATH.read_text(encoding="utf-8")
        dup_raw = raw.replace('"schema": 2,', '"schema": 2,\n  "schema": 2,')
        with tempfile.NamedTemporaryFile("w", delete=False, suffix=".json") as f:
            f.write(dup_raw)
            fname = Path(f.name)
        try:
            with self.assertRaises(pspdev_lock.LockError) as ctx:
                pspdev_lock.load_lock(fname)
            self.assertIn("duplicate key", str(ctx.exception))
        finally:
            fname.unlink(missing_ok=True)

    def test_non_integer_schema_fails(self) -> None:
        for bad_schema in (2.0, "2", True, None):
            with self.subTest(schema=bad_schema):
                data = copy.deepcopy(self.lock)
                data["schema"] = bad_schema
                with self.assertRaises(pspdev_lock.LockError):
                    pspdev_lock.validate_lock(data)

    def test_another_schema_number_is_refused(self) -> None:
        data = copy.deepcopy(self.lock)
        data["schema"] = pspdev_lock.SCHEMA + 1
        self._refused(data, f"schema must be {pspdev_lock.SCHEMA}")

    def test_invalid_release_calendar_date_fails(self) -> None:
        for bad_release in ("v20261399", "v20260230", "v20260000"):
            with self.subTest(release=bad_release):
                data = copy.deepcopy(self.lock)
                data["distribution"]["release"] = bad_release
                with self.assertRaises(pspdev_lock.LockError) as ctx:
                    pspdev_lock.validate_lock(data)
                self.assertIn("calendar date", str(ctx.exception))

    def test_omitted_optional_psplinkusb_release_validates(self) -> None:
        data = copy.deepcopy(self.lock)
        del data["components"]["psplinkusb"]["release"]
        # The schema declares psplinkusb.release optional; omission must not raise KeyError.
        pspdev_lock.validate_lock(data)

    def test_private_absolute_paths_are_rejected(self) -> None:
        windows_profile_path = "C:" + r"\Users\Example\pspdev"
        unc_path = r"\\" + "server" + r"\private\pspdev"
        home_path = "/" + "home/example/pspdev"
        posix_profile_path = "/" + "Users/example/pspdev"
        for private_path in (
            windows_profile_path,
            unc_path,
            home_path,
            posix_profile_path,
        ):
            data = copy.deepcopy(self.lock)
            data["local_verification"]["installation_method"] = private_path
            with self.assertRaises(pspdev_lock.LockError) as ctx:
                pspdev_lock.validate_lock(data)
            self.assertIn("absolute path", str(ctx.exception))

    def test_private_paths_inside_free_text_are_rejected(self) -> None:
        # A free-text field can mention a host path anywhere, not only at the
        # start; WSL mounts, /root and home-relative forms are host paths too.
        embedded = (
            "configured with --prefix=" + "/" + "home/example/pspdev",
            "installed from " + "C:" + r"\Users\Example\pspdev",
            "copied to " + "D:/pspdev",
            "built in " + "/" + "mnt/c/" + "Users/example/pspdev",
            "unpacked under " + "/" + "root/pspdev",
            "unpacked under " + "~" + "/pspdev",
            "share " + r"\\" + "server" + r"\private\pspdev",
        )
        for value in embedded:
            with self.subTest(value=value):
                data = copy.deepcopy(self.lock)
                data["local_verification"]["installation_method"] = value
                with self.assertRaises(pspdev_lock.LockError) as ctx:
                    pspdev_lock.validate_lock(data)
                self.assertIn("absolute path", str(ctx.exception))

    def test_a_posix_private_path_may_end_the_value(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["installation_method"] = "/" + "root"
        self._refused(data, "host-specific/private absolute path")

    def test_a_tilde_inside_a_word_is_not_a_home_path(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["installation_method"] = "prefix~/lib"
        pspdev_lock.validate_lock(data)

    def test_urls_and_relative_paths_in_free_text_stay_valid(self) -> None:
        for value in (
            "downloaded from https://github.com/pspdev/pspdev/releases",
            "see https://example.org/" + "home/notes and tools/PrxEncrypter",
            "reviewed at 17:48:10Z on a rootless container",
        ):
            with self.subTest(value=value):
                data = copy.deepcopy(self.lock)
                data["local_verification"]["installation_method"] = value
                pspdev_lock.validate_lock(data)

    def test_load_lock_applies_require_local_in_one_validation(self) -> None:
        _data, pending = pspdev_lock.load_lock(LOCK_PATH, require_local=True)
        self.assertEqual(
            pending,
            pspdev_lock.validate_lock(copy.deepcopy(self.lock), require_local=True),
        )

    def test_policy_cannot_enable_network_or_retail_material(self) -> None:
        for key in (
            "network_access_from_normal_build",
            "mandatory_for_hst_build_or_runtime",
            "allow_moving_refs",
            "automatic_runtime_rewrite",
            "allow_retail_or_firmware_material",
        ):
            data = copy.deepcopy(self.lock)
            data["policy"][key] = True
            with self.assertRaises(pspdev_lock.LockError):
                pspdev_lock.validate_lock(data)

    def test_complete_status_requires_complete_evidence(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["tool_versions"]["psp-gcc"] = None
        with self.assertRaises(pspdev_lock.LockError):
            pspdev_lock.validate_lock(data)

    def _refused(self, data: dict[str, Any], message: str, **kwargs: Any) -> None:
        with self.assertRaises(pspdev_lock.LockError) as ctx:
            pspdev_lock.validate_lock(data, **kwargs)
        self.assertIn(message, str(ctx.exception))

    def test_reviewed_at_must_be_an_explicit_utc_timestamp(self) -> None:
        for bad in ("2026-12-09T10:00:00+00:00", "2026-12-09T10:00:00Q"):
            with self.subTest(reviewed_at=bad):
                data = copy.deepcopy(self.lock)
                data["reviewed_at"] = bad
                self._refused(data, "UTC Z suffix")
        data = copy.deepcopy(self.lock)
        data["reviewed_at"] = "2026-13-40T10:00:00Z"
        self._refused(data, "not RFC 3339")

    def test_reviewed_at_with_no_time_of_day_is_refused_as_not_utc(self) -> None:
        # "<date>Z" becomes "<date>+00:00" inside the validator. Python parses a
        # bare date plus an offset as a naive midnight, so only the explicit
        # timezone check refuses it. This is the one input that reaches it.
        data = copy.deepcopy(self.lock)
        data["reviewed_at"] = "2026-12-09Z"
        self._refused(data, "reviewed_at must be UTC")

    def test_archive_sha256_is_null_or_lowercase_hex(self) -> None:
        for bad in ("A" * 64, "a" * 63, "g" * 64, 0):
            with self.subTest(archive_sha256=bad):
                data = copy.deepcopy(self.lock)
                data["distribution"]["archive_sha256"] = bad
                self._refused(data, "archive_sha256")

    def test_container_digest_is_null_or_sha256_form(self) -> None:
        for bad in ("sha256:" + "A" * 64, "sha256:" + "a" * 63,
                    "docker.io/pspdev@sha256:" + "a" * 64):
            with self.subTest(container_digest=bad):
                data = copy.deepcopy(self.lock)
                data["distribution"]["container_digest"] = bad
                self._refused(data, "container_digest")

    def test_snapshot_kind_and_release_disclaimer_are_enforced(self) -> None:
        data = copy.deepcopy(self.lock)
        data["snapshot"]["kind"] = "release-build"
        self._refused(data, "source-review")
        data = copy.deepcopy(self.lock)
        data["snapshot"]["relationship_to_distribution"] = (
            "The heads built the release artifacts."
        )
        self._refused(data, "avoid asserting")

    def test_the_release_disclaimer_is_read_in_any_case(self) -> None:
        data = copy.deepcopy(self.lock)
        data["snapshot"]["relationship_to_distribution"] = (
            "These heads do NOT ASSERT that they built the release artifacts."
        )
        pspdev_lock.validate_lock(data)

    def test_distribution_repository_must_be_the_official_repository(self) -> None:
        data = copy.deepcopy(self.lock)
        data["distribution"]["repository"] = "https://github.com/pspdev/pspdev-mirror"
        self._refused(data, "official pspdev/pspdev repository")

    def test_components_must_be_exactly_the_reviewed_set(self) -> None:
        data = copy.deepcopy(self.lock)
        data["components"]["pspsdk-fork"] = copy.deepcopy(data["components"]["pspsdk"])
        self._refused(data, "extra=['pspsdk-fork']")
        data = copy.deepcopy(self.lock)
        del data["components"]["psp_packages"]
        self._refused(data, "missing=['psp_packages']")

    def test_tool_versions_must_be_exactly_the_reviewed_tools(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["tool_versions"]["psp-extra"] = "1.0.0"
        self._refused(data, "extra=['psp-extra']")
        data = copy.deepcopy(self.lock)
        del data["local_verification"]["tool_versions"]["mksfoex"]
        self._refused(data, "missing=['mksfoex']")

    def test_a_tool_version_must_be_a_string(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["tool_versions"]["psp-gcc"] = 5
        self._refused(data, "tool_versions.psp-gcc must be a string")

    def test_local_verification_must_be_an_object(self) -> None:
        # A list of the right key names would pass a check of the names alone.
        data = copy.deepcopy(self.lock)
        data["local_verification"] = list(data["local_verification"])
        self._refused(data, "local_verification must be a JSON object")

    def test_a_missing_host_platform_is_refused_by_name(self) -> None:
        data = copy.deepcopy(self.lock)
        del data["local_verification"]["host_platform"]
        self._refused(data, "missing required keys: ['host_platform']")

    def test_local_verification_text_must_be_a_non_empty_string(self) -> None:
        for field, bad, message in (
            ("installation_method", 7, "must be a string"),
            ("installation_method", "", "must not be empty"),
            ("host_platform", 7, "must be a string"),
        ):
            with self.subTest(field=field, value=bad):
                data = copy.deepcopy(self.lock)
                data["local_verification"][field] = bad
                self._refused(data, f"local_verification.{field} {message}")

    def test_local_verification_status_is_pending_local_or_complete(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["status"] = "done"
        self._refused(data, "pending_local or complete")

    def test_pending_local_status_requires_pending_evidence(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"]["status"] = "pending_local"
        self._refused(data, "no evidence is pending")

    def test_pending_evidence_is_reported_and_complete_status_refuses_it(self) -> None:
        data = copy.deepcopy(self.lock)
        data["distribution"]["archive_sha256"] = None
        data["local_verification"]["status"] = "pending_local"
        pending = pspdev_lock.validate_lock(copy.deepcopy(data))
        self.assertIn(
            "distribution archive SHA-256 is pending local/download verification",
            pending,
        )
        data["local_verification"]["status"] = "complete"
        self._refused(data, "evidence remains pending")

    def test_complete_status_refuses_each_kind_of_pending_evidence(self) -> None:
        for section, field in (
            ("distribution", "archive_sha256"),
            ("distribution", "container_digest"),
            ("local_verification", "installation_method"),
            ("local_verification", "host_platform"),
        ):
            with self.subTest(field=field):
                data = copy.deepcopy(self.lock)
                data[section][field] = None
                self._refused(data, "evidence remains pending")

    def _pending_tool_lock(self) -> dict[str, Any]:
        """The committed lock with one tool version still to be checked."""
        data = copy.deepcopy(self.lock)
        data["local_verification"]["status"] = "pending_local"
        data["local_verification"]["tool_versions"]["psp-gcc"] = None
        return data

    def test_a_missing_tool_version_is_the_only_pending_evidence(self) -> None:
        self.assertEqual(
            pspdev_lock.validate_lock(self._pending_tool_lock()),
            ["local tool identities are pending: psp-gcc"],
        )

    def test_require_local_refuses_pending_evidence(self) -> None:
        data = copy.deepcopy(self.lock)
        data["distribution"]["archive_sha256"] = None
        data["local_verification"]["status"] = "pending_local"
        self._refused(data, "complete local verification required", require_local=True)

    def test_null_installation_method_and_host_platform_are_pending(self) -> None:
        data = copy.deepcopy(self.lock)
        data["local_verification"].update(installation_method=None, host_platform=None,
                                          status="pending_local")
        pending = pspdev_lock.validate_lock(data)
        self.assertIn("local installation method is pending", pending)
        self.assertIn("local host platform is pending", pending)

    def test_generated_binaries_must_keep_their_manifest_requirement(self) -> None:
        data = copy.deepcopy(self.lock)
        data["policy"]["tracked_generated_binaries_require_manifest"] = False
        self._refused(data, "must remain true")

    def test_policy_values_must_be_booleans(self) -> None:
        data = copy.deepcopy(self.lock)
        data["policy"]["tracked_generated_binaries_require_manifest"] = 1
        self._refused(data, "tracked_generated_binaries_require_manifest must be a boolean")

    def test_load_lock_refuses_a_path_that_is_not_a_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaisesRegex(pspdev_lock.LockError, "cannot read"):
                pspdev_lock.load_lock(Path(td))

    def test_empty_strings_are_refused(self) -> None:
        data = copy.deepcopy(self.lock)
        data["components"]["pspsdk"]["license_notes"] = "   "
        self._refused(data, "must not be empty")

    def test_cli_exits_1_on_a_refused_lock_and_prints_nothing_to_stdout(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            refused = root / "refused.json"
            data = copy.deepcopy(self.lock)
            data["policy"]["allow_moving_refs"] = True
            refused.write_text(json.dumps(data), encoding="utf-8")
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = pspdev_lock.main(["--lock", str(refused)])
            self.assertEqual(code, 1)
            self.assertEqual(out.getvalue(), "")
            self.assertIn("policy.allow_moving_refs must remain false", err.getvalue())

            pending = root / "pending.json"
            data = copy.deepcopy(self.lock)
            data["distribution"]["archive_sha256"] = None
            data["local_verification"]["status"] = "pending_local"
            pending.write_text(json.dumps(data), encoding="utf-8")
            err, sink = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(sink), contextlib.redirect_stderr(err):
                code = pspdev_lock.main(["--lock", str(pending), "--require-local"])
            self.assertEqual(code, 1)
            self.assertIn("complete local verification required", err.getvalue())

    def test_public_evidence_matches_lock_and_covers_every_tool(self) -> None:
        evidence = json.loads(EVIDENCE_PATH.read_text(encoding="utf-8"))
        self.assertEqual(evidence["release"], self.lock["distribution"]["release"])
        self.assertEqual(
            evidence["archive"]["local_sha256"],
            self.lock["distribution"]["archive_sha256"],
        )
        self.assertTrue(evidence["archive"]["verified"])
        self.assertEqual(
            evidence["container"]["digest"],
            self.lock["distribution"]["container_digest"],
        )
        self.assertTrue(evidence["container"]["verified_pull"])
        tools = {item["name"]: item for item in evidence["tools"]}
        self.assertEqual(set(tools), pspdev_lock.EXPECTED_TOOLS)
        for name, item in tools.items():
            self.assertRegex(item["sha256"], r"^[0-9a-f]{64}$")
            self.assertGreater(item["size"], 0)
            self.assertIn(item["sha256"], self.lock["local_verification"]["tool_versions"][name])

    def test_canonical_json_is_deterministic(self) -> None:
        a = pspdev_lock.canonical_json(copy.deepcopy(self.lock))
        b = pspdev_lock.canonical_json(copy.deepcopy(self.lock))
        self.assertEqual(a, b)
        self.assertTrue(a.endswith("\n"))
        self.assertEqual(json.loads(a), self.lock)

    def test_canonical_json_is_two_space_sorted_ascii(self) -> None:
        self.assertEqual(
            pspdev_lock.canonical_json({"b": 1, "a": "caf\u00e9"}),
            '{\n  "a": "caf\\u00e9",\n  "b": 1\n}\n',
        )

    def test_report_lists_pending_items_instead_of_none(self) -> None:
        report = pspdev_lock.render_report(self.lock, ["item one", "item two"])
        self.assertIn("- item one\n- item two\n", report)
        self.assertNotIn("- None.", report)

    def test_report_rows_follow_component_name_order(self) -> None:
        data = copy.deepcopy(self.lock)
        names = sorted(data["components"])
        data["components"] = {name: data["components"][name] for name in reversed(names)}
        report = pspdev_lock.render_report(data, [])
        positions = [report.index(f"| `{name}` |") for name in names]
        self.assertEqual(positions, sorted(positions))

    def test_report_is_deterministic_and_has_every_component(self) -> None:
        pending = pspdev_lock.validate_lock(copy.deepcopy(self.lock))
        a = pspdev_lock.render_report(self.lock, pending)
        b = pspdev_lock.render_report(self.lock, pending)
        self.assertEqual(a, b)
        for component in pspdev_lock.EXPECTED_COMPONENTS:
            self.assertIn(f"`{component}`", a)

    def test_cli_defaults_to_the_committed_lock(self) -> None:
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(pspdev_lock.main([]), 0)
        self.assertIn(f"pspdev_lock: complete: {LOCK_PATH}", stdout.getvalue())

    def test_cli_names_the_pending_items_of_a_pending_lock(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            path = root / "lock.json"
            path.write_text(json.dumps(self._pending_tool_lock()), encoding="utf-8")
            report = root / "report.md"
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                code = pspdev_lock.main(["--lock", str(path), "--report", str(report)])
            self.assertEqual(code, 0)
            self.assertIn("valid with 1 pending local item(s)", stdout.getvalue())
            self.assertIn("pending: local tool identities are pending: psp-gcc", stdout.getvalue())
            self.assertIn("- local tool identities are pending: psp-gcc",
                          report.read_text(encoding="utf-8"))

    def test_cli_creates_the_parent_folders_of_requested_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "canonical" / "nested" / "lock.json"
            report = Path(td) / "reports" / "nested" / "lock.md"
            with contextlib.redirect_stdout(io.StringIO()):
                code = pspdev_lock.main(
                    ["--lock", str(LOCK_PATH), "--json-out", str(out), "--report", str(report)]
                )
            self.assertEqual(code, 0)
            self.assertTrue(out.is_file())
            self.assertTrue(report.is_file())

    def test_cli_writes_only_requested_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "canonical.json"
            report = root / "report.md"
            rc = pspdev_lock.main(
                [
                    "--lock",
                    str(LOCK_PATH),
                    "--json-out",
                    str(out),
                    "--report",
                    str(report),
                ]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(json.loads(out.read_text(encoding="ascii")), self.lock)
            self.assertIn(
                "# PSPDEV lock audit", report.read_text(encoding="utf-8")
            )
            self.assertEqual(
                sorted(path.name for path in root.iterdir()),
                ["canonical.json", "report.md"],
            )


if __name__ == "__main__":
    unittest.main()
