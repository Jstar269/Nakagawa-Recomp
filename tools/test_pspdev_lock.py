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

    def test_report_is_deterministic_and_has_every_component(self) -> None:
        pending = pspdev_lock.validate_lock(copy.deepcopy(self.lock))
        a = pspdev_lock.render_report(self.lock, pending)
        b = pspdev_lock.render_report(self.lock, pending)
        self.assertEqual(a, b)
        for component in pspdev_lock.EXPECTED_COMPONENTS:
            self.assertIn(f"`{component}`", a)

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


class LockRefusalAndOutputPinTests(unittest.TestCase):
    """Refusals and output contracts the original suite did not exercise."""

    lock: ClassVar[dict[str, Any]]

    @classmethod
    def setUpClass(cls) -> None:
        cls.lock = json.loads(LOCK_PATH.read_text(encoding="utf-8"))

    def lock_copy(self) -> dict[str, Any]:
        return copy.deepcopy(self.lock)

    def pending_lock(self) -> dict[str, Any]:
        """The committed lock with one tool identity still unverified."""
        data = self.lock_copy()
        data["local_verification"]["status"] = "pending_local"
        data["local_verification"]["tool_versions"]["psp-gcc"] = None
        return data

    def assert_refused(self, data: dict[str, Any], *, require_local: bool = False) -> None:
        with self.assertRaises(pspdev_lock.LockError):
            pspdev_lock.validate_lock(data, require_local=require_local)

    def test_identity_fields_need_full_lowercase_hex(self) -> None:
        data = self.lock_copy()
        data["components"]["pspsdk"]["commit"] = "a" * 41
        self.assert_refused(data)
        data = self.lock_copy()
        data["distribution"]["commit"] = self.lock["distribution"]["commit"][:7]
        self.assert_refused(data)
        data = self.lock_copy()
        data["distribution"]["archive_sha256"] = "A" * 64
        self.assert_refused(data)

    def test_schema_three_is_refused(self) -> None:
        data = self.lock_copy()
        data["schema"] = 3
        self.assert_refused(data)

    def test_a_posix_private_path_may_end_the_value(self) -> None:
        data = self.lock_copy()
        data["local_verification"]["installation_method"] = "/" + "root"
        self.assert_refused(data)

    def test_a_tilde_inside_a_word_is_not_a_home_path(self) -> None:
        data = self.lock_copy()
        data["local_verification"]["installation_method"] = "prefix~/lib"
        pspdev_lock.validate_lock(data)

    def test_snapshot_relationship_avoids_the_claim_in_any_case(self) -> None:
        data = self.lock_copy()
        data["snapshot"]["relationship_to_distribution"] = (
            "These heads did NOT ASSERT that the release artifacts were built from them."
        )
        pspdev_lock.validate_lock(data)

    def test_distribution_repository_must_be_the_official_one(self) -> None:
        data = self.lock_copy()
        data["distribution"]["repository"] = "https://example.invalid/pspdev"
        self.assert_refused(data)

    def test_a_missing_component_is_a_named_refusal(self) -> None:
        data = self.lock_copy()
        del data["components"]["psplinkusb"]
        self.assert_refused(data)

    def test_a_pending_local_lock_lists_its_pending_evidence(self) -> None:
        self.assertEqual(len(pspdev_lock.validate_lock(self.pending_lock())), 1)

    def test_pending_local_status_without_pending_evidence_is_refused(self) -> None:
        data = self.lock_copy()
        data["local_verification"]["status"] = "pending_local"
        self.assert_refused(data)

    def test_complete_status_cannot_hide_pending_evidence(self) -> None:
        for field in ("archive_sha256", "container_digest"):
            data = self.lock_copy()
            data["distribution"][field] = None
            self.assert_refused(data)
        for field in ("installation_method", "host_platform"):
            data = self.lock_copy()
            data["local_verification"][field] = None
            self.assert_refused(data)

    def test_require_local_refuses_pending_evidence(self) -> None:
        self.assert_refused(self.pending_lock(), require_local=True)

    def test_every_level_rejects_an_undeclared_key(self) -> None:
        for level, extra in (
            ("root", {"extra": 1}),
            ("snapshot", {"snapshot": {"detail": "x"}}),
            ("distribution", {"distribution": {"mirror": "x"}}),
            ("local_verification", {"local_verification": {"notes": "x"}}),
        ):
            with self.subTest(level=level):
                data = self.lock_copy()
                for field, value in extra.items():
                    if isinstance(value, dict):
                        data[field].update(value)
                    else:
                        data[field] = value
                self.assert_refused(data)

    def test_local_verification_must_be_an_object(self) -> None:
        data = self.lock_copy()
        data["local_verification"] = [
            "status",
            "installation_method",
            "host_platform",
            "tool_versions",
        ]
        self.assert_refused(data)

    def test_host_platform_is_required(self) -> None:
        data = self.lock_copy()
        del data["local_verification"]["host_platform"]
        self.assert_refused(data)

    def test_local_verification_strings_must_be_non_empty(self) -> None:
        for field, bad in (
            ("installation_method", 7),
            ("installation_method", ""),
            ("host_platform", 7),
        ):
            with self.subTest(field=field, value=bad):
                data = self.lock_copy()
                data["local_verification"][field] = bad
                self.assert_refused(data)

    def test_tool_versions_are_checked_for_names_and_types(self) -> None:
        data = self.lock_copy()
        data["local_verification"]["tool_versions"]["psp-gcc-extra"] = "1.0"
        self.assert_refused(data)
        data = self.lock_copy()
        data["local_verification"]["tool_versions"]["psp-gcc"] = 5
        self.assert_refused(data)

    def test_policy_values_must_be_booleans(self) -> None:
        data = self.lock_copy()
        data["policy"]["tracked_generated_binaries_require_manifest"] = 1
        self.assert_refused(data)

    def test_reviewed_at_requires_the_z_suffix(self) -> None:
        data = self.lock_copy()
        # The last character is replaced by a space, so the value still parses as UTC once the
        # writer's Z-suffix substitution applies; only the explicit Z check can refuse it.
        data["reviewed_at"] = self.lock["reviewed_at"][:-1] + " "
        self.assert_refused(data)

    def test_container_digest_must_be_a_sha256_digest(self) -> None:
        data = self.lock_copy()
        data["distribution"]["container_digest"] = "sha256:short"
        self.assert_refused(data)

    def test_canonical_json_is_two_space_sorted_ascii(self) -> None:
        self.assertEqual(
            pspdev_lock.canonical_json({"b": 1, "a": "caf\u00e9"}),
            '{\n  "a": "caf\\u00e9",\n  "b": 1\n}\n',
        )

    def test_report_lists_pending_items_instead_of_none(self) -> None:
        report = pspdev_lock.render_report(self.lock, ["item one", "item two"])
        self.assertIn("- item one", report)
        self.assertIn("- item two", report)
        self.assertNotIn("- None.", report)

    def test_report_rows_follow_component_name_order(self) -> None:
        data = self.lock_copy()
        data["components"] = dict(reversed(list(data["components"].items())))
        report = pspdev_lock.render_report(data, [])
        positions = [report.index(f"| `{name}` |") for name in sorted(data["components"])]
        self.assertEqual(positions, sorted(positions))

    def test_cli_refusal_exits_one_on_stderr(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "lock.json"
            path.write_text(json.dumps(self.pending_lock()), encoding="utf-8")
            stdout = io.StringIO()
            stderr = io.StringIO()
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                rc = pspdev_lock.main(["--lock", str(path), "--require-local"])
            self.assertEqual(rc, 1)
            self.assertEqual(stdout.getvalue(), "")
            self.assertIn("pspdev_lock:", stderr.getvalue())

    def test_cli_creates_the_parent_folders_of_requested_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "canonical" / "nested" / "lock.json"
            report = root / "reports" / "nested" / "lock.md"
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
            self.assertTrue(out.is_file())
            self.assertTrue(report.is_file())

    def test_cli_defaults_to_the_committed_lock(self) -> None:
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(pspdev_lock.main([]), 0)
        self.assertIn("complete", stdout.getvalue())

    def test_cli_report_of_a_pending_lock_names_the_pending_items(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            path = root / "lock.json"
            path.write_text(json.dumps(self.pending_lock()), encoding="utf-8")
            report = root / "report.md"
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                rc = pspdev_lock.main(["--lock", str(path), "--report", str(report)])
            self.assertEqual(rc, 0)
            self.assertIn("pending", stdout.getvalue())
            self.assertNotIn("pspdev_lock: complete", stdout.getvalue())
            self.assertNotIn("- None.", report.read_text(encoding="utf-8"))

    def test_load_lock_refuses_a_path_that_is_not_a_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaises(pspdev_lock.LockError):
                pspdev_lock.load_lock(Path(td))


if __name__ == "__main__":
    unittest.main()
