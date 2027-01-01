#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for tools/title_qualification.py: public manifests, input profiles, launch reports and the smoke."""

from __future__ import annotations

import ast
import contextlib
import copy
import hashlib
import inspect
import io
import json
import os
from pathlib import Path
import re
import signal
import sys
import tempfile
import time
import unittest
from unittest import mock
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
sys.path.insert(0, str(TOOLS))

import library_sweep  # noqa: E402
import nk_cli  # noqa: E402
import title_manifest  # noqa: E402
import title_qualification as tq  # noqa: E402

INPUT_RUNTIME_SOURCE = ROOT / "src" / "core" / "nk_input_profile.c"
PROFILE = ROOT / "assets" / "input_profiles" / "standard-gamepad.json"
DISPLAY_SMOKE = ROOT / "assets" / "titles" / "display-smoke.json"
TITLE_ID = "display-smoke-v1"
DISPLAY_NAME = "Nakagawa Display Smoke Fixture"


def _c_table_strings(source: str, table: str) -> tuple[str, ...]:
    """The string names of one ``static const struct`` table in the runtime source, in order."""
    match = re.search(re.escape(table) + r"\[\] = \{(.*?)\n\};", source, re.DOTALL)
    if not match:
        raise AssertionError(f"table {table} not found in {INPUT_RUNTIME_SOURCE.name}")
    return tuple(re.findall(r'"([a-z_0-9]+)"', match.group(1)))


def _pass_output(*, title: str = TITLE_ID, name: str = DISPLAY_NAME, backend: str = "offscreen",
                 first_frame: str = "nonzero_pixels=130560 total_pixels=130560",
                 submissions: int = 2, exit_code: int = 0) -> str:
    lines = [
        f"[PLAYER] Launch index 1 is a bundled SAMPLE demo, not in library.json: "
        f"PLAY NOW available for TEST00006 ({name}).",
        f"[PLAYER] Spawning runtime: C:\\path\\build\\{title}\\{title}.exe (ISO: tests/fixtures/display_smoke/generate.py)",
        f"BOOT_EVENT phase=window_ready backend={backend}",
        "BOOT_EVENT phase=guest_start mode=scheduler entry=0x08810000",
        f"BOOT_EVENT phase=first_frame source=cpu {first_frame}",
    ]
    for frame in range(1, submissions + 1):
        lines.append(f"BOOT_EVENT phase=frame_present backend=offscreen frame={frame}")
        lines.append(f"HOST_PRESENT_SUBMITTED f={frame} buf=0x04000000 fmt=3 stride=512")
    lines.append(f"[PLAYER] --launch-index child exited with code {exit_code}.")
    return "\n".join(lines) + "\n"


def _public_manifest() -> dict:
    returned: dict[str, Any] = title_manifest.validate_manifest(title_manifest.load_manifest(DISPLAY_SMOKE))
    return returned


class BuildEvidenceTests(unittest.TestCase):
    def test_rebuild_records_evidence_and_replaces_stale_artifact(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "build"
            artifact = tq.staged_executable(root, TITLE_ID)
            artifact.parent.mkdir(parents=True)
            artifact.write_bytes(b"stale")
            player = root / "player"
            player.write_bytes(b"player")
            args = tq.build_parser().parse_args([
                "--build-root", str(root), "build-smoke", "--player", str(player)])

            def compile_fixture(*args, **kwargs):
                self.assertFalse(artifact.exists())
                artifact.write_bytes(b"fresh")
                return mock.Mock(returncode=0)

            def check_git(cmd, **kwargs):
                if "status" in cmd:
                    return ""
                return "a" * 40

            with mock.patch.object(tq.subprocess, "check_output", side_effect=check_git), \
                    mock.patch.object(tq.subprocess, "run", side_effect=compile_fixture), \
                    mock.patch.object(tq, "compiler_identity", return_value="gcc:" + "b" * 64), \
                    mock.patch.object(tq, "run_player", return_value=(0, _pass_output(), False, 1)):
                self.assertEqual(tq.cmd_build_smoke(args), 0)
            report = json.loads((root / TITLE_ID / "title-qualification" / tq.REPORT_NAME).read_text())
            self.assertEqual(report["build_evidence"]["source_revision"], "a" * 40)
            self.assertEqual(report["build_evidence"]["command"], "make -B display-smoke player")
            self.assertEqual(report["build_evidence"]["compiler_identity"], "gcc:" + "b" * 64)
            self.assertEqual(report["build_evidence"]["compile_result"], "PASS")
            self.assertEqual(report["stages"]["compile"]["status"], "PASS")
            tq.verify_build_evidence(report, root)

    def test_dirty_working_tree_is_refused_by_build_smoke(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "build"
            args = tq.build_parser().parse_args([
                "--build-root", str(root), "build-smoke", "--player", str(root / "player")])

            def dirty_git(cmd, **kwargs):
                if "status" in cmd:
                    return " M src/player/main.c\n"
                return "a" * 40

            out = io.StringIO()
            with mock.patch.object(tq.subprocess, "check_output", side_effect=dirty_git), \
                    contextlib.redirect_stdout(out):
                self.assertEqual(tq.cmd_build_smoke(args), 2)
            self.assertIn("BUILD_SOURCE_DIRTY", out.getvalue())

    def test_missing_and_tampered_evidence_are_refused(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            artifact = tq.staged_executable(root, TITLE_ID)
            artifact.parent.mkdir(parents=True)
            artifact.write_bytes(b"fresh build")
            report = tq.staging_failure_report()
            with self.assertRaises(tq.QualificationError):
                tq.verify_build_evidence(report, root)
            report["build_evidence"] = tq.build_evidence(root, TITLE_ID, "gcc:" + "b" * 64, "a" * 40)
            report["stages"]["compile"] = {"status": "PASS", "duration_ms": 1}
            tq.verify_build_evidence(report, root)
            artifact.write_bytes(b"stale build")
            with self.assertRaises(tq.QualificationError):
                tq.verify_build_evidence(report, root)
            artifact.unlink()
            with self.assertRaises(tq.QualificationError):
                tq.verify_build_evidence(report, root)
            artifact.write_bytes(b"fresh build")
            report["build_evidence"]["artifact_sha256"] = "0" * 64
            with self.assertRaises(tq.QualificationError):
                tq.verify_build_evidence(report, root)


class InputProfileVocabularyTests(unittest.TestCase):
    """The public profile and its validator use exactly the runtime's vocabulary."""

    @classmethod
    def setUpClass(cls):
        cls.source = INPUT_RUNTIME_SOURCE.read_text(encoding="utf-8")
        cls.valid = tq.load_public_json(PROFILE)

    def test_public_profile_validates(self):
        tq.validate_input_profile(copy.deepcopy(self.valid))

    def test_psp_controls_match_runtime_table_in_order(self):
        self.assertEqual(tq.PSP_CONTROLS, _c_table_strings(self.source, "kPspButtons"))

    def test_psp_axes_match_runtime_table(self):
        self.assertEqual(tq.PSP_AXES, _c_table_strings(self.source, "kPspAxes"))

    def test_host_names_match_runtime_tables(self):
        self.assertEqual(set(tq.HOST_BUTTONS), set(_c_table_strings(self.source, "kHostButtons")))
        self.assertEqual(set(tq.HOST_AXES), set(_c_table_strings(self.source, "kHostAxes")))

    def test_navigation_actions_match_runtime_table(self):
        self.assertEqual(set(tq.NAV_ACTIONS), set(_c_table_strings(self.source, "kNavActions")))

    def _refused(self, document: dict, fragment: str):
        with self.assertRaises(tq.QualificationError) as raised:
            tq.validate_input_profile(document)
        self.assertIn(fragment, str(raised.exception))

    def test_refuses_missing_control_entry(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"] = [e for e in document["psp_bindings"] if e["control"] != "hold"]
        self._refused(document, "no entry for 'hold'")

    def test_refuses_duplicate_control(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"].append({"control": "cross", "primary": "west"})
        self._refused(document, "duplicate binding for 'cross'")

    def test_refuses_unknown_control(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][0]["control"] = "analog"
        self._refused(document, "unknown name 'analog'")

    def test_refuses_unknown_navigation_action(self):
        document = copy.deepcopy(self.valid)
        document["navigation_bindings"][0]["action"] = "submit"
        self._refused(document, "unknown name 'submit'")

    def test_refuses_unrecognized_host_input(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][10]["primary"] = "gamepad_x"
        self._refused(document, "unrecognized host input 'gamepad_x'")

    def test_refuses_unknown_prefixed_host_button(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][10]["primary"] = "button:bogus"
        self._refused(document, "unknown host button 'bogus'")

    def test_refuses_empty_binding_string(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][10]["primary"] = ""
        self._refused(document, "non-empty string")

    def test_refuses_binding_entry_naming_no_source(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][10] = {"control": "cross"}
        self._refused(document, 'names neither "primary" nor "secondary"')

    def test_refuses_one_host_source_driving_two_controls(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][10]["primary"] = "back"
        self._refused(document, "bound to both 'select' and 'cross'")

    def test_refuses_out_of_range_trigger_threshold(self):
        document = copy.deepcopy(self.valid)
        document["calibration"]["trigger_threshold"] = 40000
        self._refused(document, "trigger_threshold")

    def test_refuses_combined_deadzones_at_the_limit(self):
        document = copy.deepcopy(self.valid)
        document["calibration"]["analog_x"]["deadzone_inner"] = 32767
        self._refused(document, "combined deadzones")

    def test_refuses_unknown_analog_host_axis(self):
        document = copy.deepcopy(self.valid)
        document["calibration"]["analog_y"]["host_axis"] = "hat"
        self._refused(document, "analog_y.host_axis")

    def test_refuses_non_boolean_inversion(self):
        document = copy.deepcopy(self.valid)
        document["calibration"]["analog_x"]["inverted"] = "no"
        self._refused(document, "must be a boolean")

    def test_refuses_schema_version_one(self):
        document = copy.deepcopy(self.valid)
        document["schema_version"] = 1
        self._refused(document, "schema_version 2")

    def test_refuses_per_title_entries_in_public_profile(self):
        document = copy.deepcopy(self.valid)
        document["per_title"] = [{"disc_id": "TEST00006", "profile": {}}]
        self._refused(document, "is not a field of the public input profile")

    def test_accepts_and_refuses_stick_threshold_bindings(self):
        document = copy.deepcopy(self.valid)
        document["psp_bindings"][2]["secondary"] = "+rightx@20000"
        document["psp_bindings"][3]["secondary"] = "-righty@1"
        tq.validate_input_profile(document)
        for bad in ("+rightx@0", "+rightx@32768", "+rightx@", "+rightx@-5", "+rightx@20000x", "+bogus@100"):
            with self.subTest(bad=bad):
                doc = copy.deepcopy(self.valid)
                doc["psp_bindings"][2]["secondary"] = bad
                with self.assertRaises(tq.QualificationError):
                    tq.validate_input_profile(doc)

    def test_refuses_equivalent_shared_psp_sources_and_navigation_sources(self):
        # button:south and bare south
        doc = copy.deepcopy(self.valid)
        doc["psp_bindings"][0]["primary"] = "button:south"
        self._refused(doc, "bound to both 'select' and 'cross'")
        # case-insensitive match: SOUTH and south
        doc = copy.deepcopy(self.valid)
        doc["psp_bindings"][0]["primary"] = "SOUTH"
        self._refused(doc, "bound to both 'select' and 'cross'")
        # bare trigger and trigger: prefix
        doc = copy.deepcopy(self.valid)
        doc["psp_bindings"][0]["primary"] = "trigger:left_trigger"
        self._refused(doc, "bound to both 'select' and 'ltrigger'")
        # +axis@threshold and +axis share the same positive axis source
        doc = copy.deepcopy(self.valid)
        doc["psp_bindings"][0]["primary"] = "+rightx@20000"
        doc["psp_bindings"][1]["primary"] = "+rightx"
        self._refused(doc, "bound to both 'select' and 'start'")
        # navigation_bindings shared source
        doc = copy.deepcopy(self.valid)
        doc["navigation_bindings"][0]["primary"] = "east"  # cancel already uses east
        self._refused(doc, "bound to both 'confirm' and 'cancel'")

    def test_refuses_axis_calibration_range_and_duplicate_host_axis(self):
        # min_val >= max_val
        doc = copy.deepcopy(self.valid)
        doc["calibration"]["analog_x"]["min_val"] = 100
        doc["calibration"]["analog_x"]["max_val"] = 100
        self._refused(doc, "min_val")
        # rest outside [min_val, max_val]
        doc = copy.deepcopy(self.valid)
        doc["calibration"]["analog_x"]["min_val"] = -1000
        doc["calibration"]["analog_x"]["max_val"] = 1000
        doc["calibration"]["analog_x"]["rest"] = 2000
        self._refused(doc, "rest")
        # analog_x and analog_y on the same host_axis
        doc = copy.deepcopy(self.valid)
        doc["calibration"]["analog_y"]["host_axis"] = doc["calibration"]["analog_x"]["host_axis"]
        self._refused(doc, "bound to both 'analog_x' and 'analog_y'")


class ManifestContractTests(unittest.TestCase):

    def test_checked_in_public_manifests_pass_the_route(self):
        paths = [path for path in sorted(tq.TITLE_DIR.glob("*.json")) if not tq._is_checked_in_retail(path)]
        self.assertTrue(paths)
        for path in paths:
            with self.subTest(manifest=path.name):
                tq.load_public_manifest(path)

    def test_the_checked_in_retail_manifest_is_named_as_skipped_and_refused_when_named(self):
        hst = tq.TITLE_DIR / "hst-ucus98701.json"
        self.assertTrue(tq._is_checked_in_retail(hst))
        retail = [path.name for path in sorted(tq.TITLE_DIR.glob("*.json")) if tq._is_checked_in_retail(path)]
        self.assertEqual(retail, ["hst-ucus98701.json"])
        with contextlib.redirect_stdout(io.StringIO()) as output:
            status = tq.main(["validate"])
        self.assertEqual(status, 0, output.getvalue())
        self.assertIn("SKIP manifest hst-ucus98701.json", output.getvalue())
        self.assertIn("skipped=1", output.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as output:
            status = tq.main(["validate", "--manifest", str(hst)])
        self.assertEqual(status, 2, output.getvalue())
        self.assertIn("local-only", output.getvalue())

    def test_manifest_schema_agrees_with_the_normative_validator(self):
        self.assertEqual(tq.manifest_schema_problems(), [])

    def test_retail_manifest_is_refused_as_local_only(self):
        manifest = json.loads(DISPLAY_SMOKE.read_text(encoding="utf-8"))
        manifest["id"] = "retail-probe-v1"
        manifest["kind"] = "retail"
        manifest["disc"] = {"id": "ABCD12345", "region": "OTHER", "revision_policy": "exact-disc-id"}
        with tempfile.TemporaryDirectory(prefix="tq-retail-") as temp:
            path = Path(temp) / "retail.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            with self.assertRaises(tq.QualificationError) as raised:
                tq.load_public_manifest(path)
        self.assertIn("local-only", str(raised.exception))

    def test_disc_image_declaration_is_refused(self):
        manifest = _public_manifest()
        manifest["filesystem"]["disc_image"] = "GAME.ISO"
        self.assertTrue(any("disc_image" in p for p in tq.declared_path_problems(manifest)))

    def test_missing_build_is_named_when_required(self):
        manifest = _public_manifest()
        with tempfile.TemporaryDirectory(prefix="tq-build-") as temp:
            problems = tq.staging_problems(
                manifest, runtime_root=ROOT, build_root=Path(temp), require_build=True)
        self.assertTrue(any("not built" in p and TITLE_ID in p for p in problems), problems)

    def test_missing_build_is_not_a_validation_failure_by_default(self):
        manifest = _public_manifest()
        with tempfile.TemporaryDirectory(prefix="tq-build-") as temp:
            problems = tq.staging_problems(
                manifest, runtime_root=ROOT, build_root=Path(temp), require_build=False)
        self.assertEqual(problems, [])


class LaunchReportTests(unittest.TestCase):
    """Reports are bring-up-schema documents, and their failure classes are the sweep's blocker codes."""

    def _report(self, output: str | None = None, **kwargs) -> dict:
        options = {"returncode": 0, "timed_out": False, "duration_ms": 10}
        options.update(kwargs)
        report: dict = tq.launch_report(
            title=_public_manifest(),
            output=_pass_output() if output is None else output,
            **options,
        )
        return report

    def _assert_bringup_valid(self, report: dict):
        nk_cli.validate_bringup_report(report)

    def test_pass_is_a_schema_valid_first_presented_frame(self):
        report = self._report()
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["stages"]["inspect"]["status"], "PASS")
        for stage in ("prepare_import", "analyze", "codegen", "compile", "build_package"):
            self.assertEqual(report["stages"][stage]["status"], "NOT_RUN", stage)
        self.assertEqual(report["stages"]["launch"]["status"], "PASS")
        self.assertEqual(report["presentation"]["status"], "FRAME_SUBMITTED")
        self.assertEqual(report["presentation"]["frame_submissions"], 2)
        self.assertEqual(report["presentation"]["backend"], "offscreen")
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        self.assertEqual(report["process_exit_code"], 0)
        self.assertEqual(library_sweep._furthest_stage(report), "first presented frame")

    def test_missing_presented_frames_is_no_frame_submissions(self):
        output = "\n".join(
            line for line in _pass_output(submissions=0).splitlines()
            if not line.startswith(("HOST_PRESENT_SUBMITTED", "BOOT_EVENT phase=frame_present"))
        )
        report = self._report(output)
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "NO_FRAME_SUBMISSIONS")
        self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
        self.assertEqual(library_sweep._furthest_stage(report), "launch")

    def test_absent_first_checkpoint_is_display_progress_unverified(self):
        output = "\n".join(
            line for line in _pass_output().splitlines() if "first_frame" not in line)
        report = self._report(output)
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "DISPLAY_PROGRESS_UNVERIFIED")

    def test_blank_first_checkpoint_is_display_progress_unverified(self):
        report = self._report(_pass_output(first_frame="nonzero_pixels=0 total_pixels=130560"))
        self.assertEqual(report["failure_class"], "DISPLAY_PROGRESS_UNVERIFIED")

    def test_windowed_backend_is_not_accepted_by_the_offscreen_route(self):
        report = self._report(_pass_output(backend="vulkan"))
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "DISPLAY_PROGRESS_UNVERIFIED")

    def test_another_runtime_is_refused_as_launch_failed(self):
        report = self._report(_pass_output(title="synthetic-title2-v1"))
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "LAUNCH_FAILED")

    def test_player_title_name_mismatch_is_launch_failed(self):
        report = self._report(_pass_output(name="Some Other Fixture"))
        self.assertEqual(report["failure_class"], "LAUNCH_FAILED")

    def test_nonzero_child_exit_is_launch_failed(self):
        report = self._report(_pass_output(exit_code=3), returncode=3)
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "LAUNCH_FAILED")
        self.assertEqual(report["exit_classification"], "EXITED_NONZERO")
        self.assertEqual(report["process_exit_code"], 3)

    def test_native_crash_report_is_named(self):
        output = _pass_output(exit_code=1) + "=== PSP RECOMPILER CRASH REPORT ===\n"
        report = self._report(output, returncode=1)
        self._assert_bringup_valid(report)
        self.assertEqual(report["runtime_output_kind"], "NATIVE_CRASH_REPORT")
        self.assertEqual(report["failure_class"], "NATIVE_RUNTIME_CRASH")

    def test_timeout_is_launch_timeout_with_no_exit_code(self):
        report = self._report("", returncode=None, timed_out=True, duration_ms=120000)
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT")
        self.assertEqual(report["exit_classification"], "TIMED_OUT")
        self.assertIsNone(report["process_exit_code"])
        self.assertEqual(report["stages"]["launch"]["status"], "TIMED_OUT")
        self.assertEqual(library_sweep._furthest_stage(report), "launch")

    def test_missing_entry_is_inspection_failure_without_claiming_compile_ran(self):
        report = tq.staging_failure_report()
        self._assert_bringup_valid(report)
        self.assertEqual(report["failure_class"], "ENTRY_NOT_COMPILED")
        self.assertEqual(report["reached_stage"], "inspect")
        self.assertEqual(report["stages"]["inspect"]["status"], "FAIL")
        for stage in ("prepare_import", "analyze", "codegen", "compile", "build_package", "launch"):
            self.assertEqual(report["stages"][stage]["status"], "NOT_RUN", stage)
        self.assertEqual(report["stages"]["launch"]["status"], "NOT_RUN")
        self.assertEqual(library_sweep._furthest_stage(report), "identify")

    def test_every_failure_class_is_in_the_sweep_vocabulary(self):
        outputs = [
            (_pass_output(submissions=0), 0, False),
            (_pass_output(), 3, False),
            ("", None, True),
            (_pass_output(backend="vulkan"), 0, False),
            (_pass_output(title="other-v1"), 0, False),
        ]
        classes = {self._report(output, returncode=code, timed_out=timed)["failure_class"]
                   for output, code, timed in outputs}
        classes.add(tq.staging_failure_report()["failure_class"])
        self.assertLessEqual(classes, library_sweep._PUBLIC_BLOCKER_CODES)

    def test_issue_numbers_are_the_schema_allowlist(self):
        report = self._report(_pass_output(submissions=0))
        self.assertLessEqual(set(report["issue_numbers"]), set(library_sweep._PUBLIC_ISSUE_NUMBERS))


class SandboxAndStagingTests(unittest.TestCase):

    def test_child_environment_points_every_user_location_into_the_sandbox(self):
        base = {"PATH": "x", "SR_FLIGHT": "ge,present", "SR_DATAROOT": "C:/elsewhere",
                "NK_INPUT_PROFILE": "C:/outside.json", "SR_INPUT_PROFILE": "C:/outside2.json",
                "SR_MEMSTICK": "C:/real/saves", "SR_CODE_CAPTURE": "C:/real/captures",
                "LOCALAPPDATA": "C:/real/profile"}
        with tempfile.TemporaryDirectory(prefix="tq-env-") as temp:
            sandbox = Path(temp)
            env = tq.child_environment(base, sandbox)
            self.assertEqual(env["LOCALAPPDATA"], str(sandbox / "localappdata"))
            self.assertEqual(env["APPDATA"], str(sandbox / "appdata"))
            # The POSIX player resolves these (nk_platform_posix.c); the smoke must not touch ~.
            self.assertEqual(env["HOME"], str(sandbox / "home"))
            for name, leaf in (("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"),
                               ("XDG_CACHE_HOME", "cache"), ("XDG_STATE_HOME", "state")):
                self.assertEqual(env[name], str(sandbox / "xdg" / leaf), name)
            self.assertEqual(env["SR_VIDEO"], "offscreen")
            self.assertEqual(env["SDL_VIDEODRIVER"], "dummy")
            self.assertEqual(env["SDL_AUDIODRIVER"], "dummy")
            self.assertNotIn("SR_FLIGHT", env)
            self.assertNotIn("SR_DATAROOT", env)
            self.assertNotIn("NK_INPUT_PROFILE", env)
            self.assertNotIn("SR_INPUT_PROFILE", env)
            self.assertNotIn("SR_MEMSTICK", env)
            self.assertNotIn("SR_CODE_CAPTURE", env)
            self.assertEqual(base["LOCALAPPDATA"], "C:/real/profile")

    def test_child_environment_sets_only_the_standard_sdl_names(self):
        with tempfile.TemporaryDirectory(prefix="tq-sdl-") as temp:
            env = tq.child_environment({"PATH": "x"}, Path(temp))
        self.assertEqual(sorted(key for key in env if key.startswith("SDL_")),
                         ["SDL_AUDIODRIVER", "SDL_VIDEODRIVER"])

    def test_input_profile_is_staged_where_the_player_reads_it(self):
        with tempfile.TemporaryDirectory(prefix="tq-profile-") as temp:
            sandbox = Path(temp)
            staged = tq.stage_input_profile(sandbox, PROFILE)
            self.assertEqual(staged, sandbox / "user-data" / "config" / "input_profile.json")
            self.assertEqual(staged.read_bytes(), PROFILE.read_bytes())

    def test_launch_command_isolates_user_data_and_names_the_sample(self):
        with tempfile.TemporaryDirectory(prefix="tq-cmd-") as temp:
            command = tq.launch_command(Path("player.exe"), Path(temp), ROOT, 1)
        self.assertIn("--demo", command)
        self.assertIn("--launch-index=1", command)
        self.assertTrue(any(arg.startswith("--user-data-root=") for arg in command))


class LaunchProcessTests(unittest.TestCase):

    def test_a_hung_launch_is_stopped_at_the_timeout(self):
        hang = [sys.executable, "-c", "import time; time.sleep(60)"]
        with tempfile.TemporaryDirectory(prefix="tq-hang-") as temp:
            with mock.patch.object(tq, "launch_command", return_value=hang):
                returncode, _output, timed_out, duration_ms = tq.run_player(
                    Path(sys.executable), Path(temp), ROOT, 1, timeout_seconds=2)
        self.assertTrue(timed_out)
        self.assertIsNone(returncode)
        self.assertLess(duration_ms, 30000)

    def test_second_communicate_timeout_still_returns_timed_out(self):
        fake = mock.Mock(pid=4242, returncode=None, stdout=mock.Mock())
        fake.communicate.side_effect = [
            tq.subprocess.TimeoutExpired(cmd="player", timeout=2),
            tq.subprocess.TimeoutExpired(cmd="player", timeout=10, output="partial output"),
        ]
        with tempfile.TemporaryDirectory(prefix="tq-hang2-") as temp, \
                mock.patch.object(tq.subprocess, "Popen", return_value=fake), \
                mock.patch.object(tq, "_stop_process_tree"):
            returncode, output, timed_out, _ = tq.run_player(
                Path("player"), Path(temp), ROOT, 1, timeout_seconds=2)
        self.assertTrue(timed_out)
        self.assertIsNone(returncode)
        self.assertEqual(output, "partial output")
        fake.kill.assert_called_once_with()
        fake.stdout.close.assert_called_once_with()


class PosixProcessGroupTests(unittest.TestCase):
    """The stop path and the session it depends on. The POSIX branch is driven by mocks, so it runs on any host."""

    def test_child_is_started_as_its_own_session_leader_on_posix(self):
        fake = mock.Mock(returncode=0)
        fake.communicate.return_value = ("", None)
        with tempfile.TemporaryDirectory(prefix="tq-session-") as temp:
            # Path objects are built before os.name is patched: pathlib cannot create a PosixPath on Windows.
            sandbox, player = Path(temp), Path("player")
            with mock.patch.object(tq, "launch_command", return_value=["player"]), \
                    mock.patch.object(tq, "child_environment", return_value={}), \
                    mock.patch.object(tq.os, "name", "posix"), \
                    mock.patch.object(tq.subprocess, "Popen", return_value=fake) as popen:
                tq.run_player(player, sandbox, ROOT, 1, timeout_seconds=5)
        self.assertIs(popen.call_args.kwargs["start_new_session"], True)

    def test_windows_stop_keeps_the_taskkill_tree_kill(self):
        process = mock.Mock(pid=4242)
        with mock.patch.object(tq.os, "name", "nt"), \
                mock.patch.object(tq.subprocess, "run") as run:
            tq._stop_process_tree(process)
        run.assert_called_once_with(
            ["taskkill", "/PID", "4242", "/T", "/F"], capture_output=True, check=False)
        process.kill.assert_not_called()

    def test_posix_stop_signals_the_group_the_child_leads(self):
        process = mock.Mock(pid=4242)
        with mock.patch.object(tq.os, "name", "posix"), \
                mock.patch.object(tq.os, "getpgid", return_value=4242, create=True), \
                mock.patch.object(tq.os, "killpg", create=True) as killpg, \
                mock.patch.object(signal, "SIGKILL", 9, create=True):
            tq._stop_process_tree(process)
        killpg.assert_called_once_with(4242, 9)
        process.kill.assert_not_called()

    def test_posix_stop_falls_back_to_the_child_when_the_group_is_gone(self):
        process = mock.Mock(pid=4242)
        with mock.patch.object(tq.os, "name", "posix"), \
                mock.patch.object(tq.os, "getpgid", side_effect=ProcessLookupError, create=True), \
                mock.patch.object(tq.os, "killpg", create=True) as killpg:
            tq._stop_process_tree(process)
        killpg.assert_not_called()
        process.kill.assert_called_once_with()

    def test_posix_stop_falls_back_to_the_child_when_the_group_signal_fails(self):
        process = mock.Mock(pid=4242)
        with mock.patch.object(tq.os, "name", "posix"), \
                mock.patch.object(tq.os, "getpgid", return_value=4242, create=True), \
                mock.patch.object(tq.os, "killpg", side_effect=PermissionError, create=True), \
                mock.patch.object(signal, "SIGKILL", 9, create=True):
            tq._stop_process_tree(process)
        process.kill.assert_called_once_with()

    def test_posix_stop_never_signals_a_group_the_child_does_not_lead(self):
        process = mock.Mock(pid=4242)
        with mock.patch.object(tq.os, "name", "posix"), \
                mock.patch.object(tq.os, "getpgid", return_value=1000, create=True), \
                mock.patch.object(tq.os, "killpg", create=True) as killpg:
            tq._stop_process_tree(process)
        killpg.assert_not_called()
        process.kill.assert_called_once_with()

    def test_interrupt_stops_the_player_tree_before_it_propagates(self):
        fake = mock.Mock(pid=4242, returncode=None)
        fake.communicate.side_effect = KeyboardInterrupt
        with tempfile.TemporaryDirectory(prefix="tq-interrupt-") as temp, \
                mock.patch.object(tq.subprocess, "Popen", return_value=fake), \
                mock.patch.object(tq, "_stop_process_tree") as stop:
            with self.assertRaises(KeyboardInterrupt):
                tq.run_player(Path("player"), Path(temp), ROOT, 1, timeout_seconds=5)
        stop.assert_called_once_with(fake)
        fake.wait.assert_called_once_with()


def _process_state(pid: int) -> str:
    """The process's /proc state letter (Linux), or "gone" once its entry has disappeared.

    The entry can disappear between opening and reading the stat file: the open succeeds and
    the read raises ProcessLookupError (ESRCH). Both spellings of "gone" mean not running.
    """
    try:
        with open(f"/proc/{pid}/stat", encoding="utf-8") as handle:
            return handle.read().rsplit(")", 1)[1].split()[0]
    except (FileNotFoundError, ProcessLookupError):
        return "gone"


def _wait_until_stopped(pid: int, deadline_seconds: float) -> str:
    """Wait until the process stops running, at most deadline_seconds; returns its last state.

    The output pipe reaches end of file when a killed process closes its files, which the
    kernel does a moment before the process becomes a zombie (#5165), so a check made the
    instant the pipe closes can still see it running. This waits for the exit itself. A
    process that never stops comes back with its running state once the deadline passes,
    so a real hang still fails, by name.
    """
    deadline = time.monotonic() + deadline_seconds
    while True:
        state = _process_state(pid)
        if state in {"gone", "Z", "X"} or time.monotonic() >= deadline:
            return state
        time.sleep(0.01)


@unittest.skipUnless(
    os.name == "posix" and Path("/proc/self/stat").is_file(),
    "real POSIX process groups need /proc to see the grandchild; Windows stops the tree with taskkill",
)
class PosixGroupStopTests(unittest.TestCase):

    def test_a_timed_out_launch_takes_its_grandchild_down_with_it(self):
        # The grandchild sleeps 20 s and holds the output pipe. Stopping only the shell would
        # leave run_player waiting for the grandchild to exit on its own.
        command = ["sh", "-c", 'sleep 20 & echo "GRANDCHILD=$!"; wait']
        with tempfile.TemporaryDirectory(prefix="tq-group-") as temp:
            with mock.patch.object(tq, "launch_command", return_value=command):
                _returncode, output, timed_out, duration_ms = tq.run_player(
                    Path("player"), Path(temp), ROOT, 1, timeout_seconds=2)
        grandchild = int(next(line for line in output.splitlines() if line.startswith("GRANDCHILD=")).split("=", 1)[1])
        self.assertTrue(timed_out)
        self.assertLess(duration_ms, 10000)
        state = _wait_until_stopped(grandchild, 5.0)
        self.assertIn(state, {"gone", "Z", "X"},
                      f"the grandchild (pid {grandchild}) was still running, state {state}, "
                      "5 s after run_player stopped its process group")


class PublicNkCliSurfaceTests(unittest.TestCase):
    """title_qualification reaches nk_cli through public names; the underscore names remain as aliases."""

    PUBLIC = ("new_bringup_report", "runtime_output_kind", "set_bringup_presentation", "write_bringup_file")

    def test_public_names_import_and_are_documented(self):
        from nk_cli import (
            new_bringup_report, runtime_output_kind, set_bringup_presentation, write_bringup_file,
        )
        for function in (new_bringup_report, runtime_output_kind, set_bringup_presentation, write_bringup_file):
            with self.subTest(name=function.__name__):
                self.assertTrue(inspect.getdoc(function))

    def test_title_qualification_calls_no_underscore_nk_cli_attribute(self):
        tree = ast.parse(Path(tq.__file__).read_text(encoding="utf-8"))
        private = sorted({
            node.attr for node in ast.walk(tree)
            if isinstance(node, ast.Attribute)
            and isinstance(node.value, ast.Name)
            and node.value.id == "nk_cli"
            and node.attr.startswith("_")
        })
        self.assertEqual(private, [])

    def test_private_names_remain_aliases_of_the_public_ones(self):
        for name in self.PUBLIC:
            with self.subTest(name=name):
                self.assertIs(getattr(nk_cli, "_" + name), getattr(nk_cli, name))


class CommandHelpTests(unittest.TestCase):
    """Exit status 2 means different things per subcommand, and the help text says so."""

    def test_help_states_what_exit_status_two_means_for_each_command(self):
        parser = tq.build_parser()
        for command, phrase in (("validate", "fails validation"), ("smoke", "refused before any launch")):
            with self.subTest(command=command):
                output = io.StringIO()
                with contextlib.redirect_stdout(output), self.assertRaises(SystemExit):
                    parser.parse_args([command, "--help"])
                text = " ".join(output.getvalue().split())
                self.assertIn("Exit status", text)
                self.assertIn(phrase, text)


class SmokeRouteRefusalTests(unittest.TestCase):

    def test_titles_without_a_public_launch_surface_are_refused_by_name(self):
        with tempfile.TemporaryDirectory(prefix="tq-refuse-") as temp:
            with self.assertRaises(tq.QualificationError) as raised:
                tq.run_smoke(
                    ROOT / "assets" / "titles" / "synthetic.json",
                    build_root=Path(temp), input_profile=PROFILE, player=Path(temp) / "p.exe")
        self.assertIn("no public launch surface", str(raised.exception))

    def test_retail_titles_are_refused_before_any_launch(self):
        manifest = json.loads(DISPLAY_SMOKE.read_text(encoding="utf-8"))
        manifest["id"] = "display-smoke-v1"
        manifest["kind"] = "retail"
        manifest["disc"] = {"id": "ABCD12345", "region": "OTHER", "revision_policy": "exact-disc-id"}
        with tempfile.TemporaryDirectory(prefix="tq-retail-smoke-") as temp:
            path = Path(temp) / "retail.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            with self.assertRaises(tq.QualificationError):
                tq.run_smoke(path, build_root=Path(temp), input_profile=PROFILE, player=Path(temp) / "p.exe")

    def test_unbuilt_fixture_writes_a_schema_valid_entry_not_compiled_report(self):
        with tempfile.TemporaryDirectory(prefix="tq-unbuilt-") as temp:
            build_root = Path(temp)
            status, report_path, report = tq.run_smoke(
                DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE,
                player=build_root / "no-such-player.exe")
            written = json.loads(report_path.read_text(encoding="utf-8"))
        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "ENTRY_NOT_COMPILED")
        self.assertEqual(report["reached_stage"], "inspect")
        self.assertEqual(report["stages"]["inspect"]["status"], "FAIL")
        self.assertEqual(report["stages"]["compile"]["status"], "NOT_RUN")
        self.assertEqual(report["stages"]["launch"]["status"], "NOT_RUN")
        nk_cli.validate_bringup_report(written)
        self.assertEqual(written, report)

    def test_existing_executable_does_not_claim_this_smoke_compiled_it(self):
        with tempfile.TemporaryDirectory(prefix="tq-prebuilt-") as temp:
            build_root = Path(temp) / "build"
            candidate = tq.staged_executable(build_root, TITLE_ID)
            candidate.parent.mkdir(parents=True)
            candidate.write_bytes(b"pre-existing staged artifact")
            player = Path(temp) / "nakagawa_player.exe"
            player.write_bytes(b"native player fixture")
            with mock.patch.object(
                    tq, "run_player", return_value=(0, _pass_output(), False, 17)):
                status, report_path, report = tq.run_smoke(
                    DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE, player=player)
            written = json.loads(report_path.read_text(encoding="utf-8"))

        self.assertEqual(status, 0)
        self.assertEqual(report["stages"]["inspect"]["status"], "PASS")
        for stage in ("prepare_import", "analyze", "codegen", "compile", "build_package"):
            self.assertEqual(report["stages"][stage]["status"], "NOT_RUN", stage)
        self.assertEqual(report["stages"]["launch"]["status"], "PASS")
        self.assertEqual(report["presentation"]["status"], "FRAME_SUBMITTED")
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        nk_cli.validate_bringup_report(written)
        self.assertEqual(written, report)

    def test_cli_validates_the_checked_in_assets(self):
        with contextlib.redirect_stdout(io.StringIO()) as output:
            status = tq.main(["validate"])
        self.assertEqual(status, 0, output.getvalue())


class InputProfileBoundaryTests(unittest.TestCase):
    """Limits and shapes of the public input profile that a user's own profile edit can hit."""

    valid: dict

    @classmethod
    def setUpClass(cls) -> None:
        cls.valid = tq.load_public_json(PROFILE)

    def _doc(self) -> dict:
        return copy.deepcopy(self.valid)

    def _refused(self, document: dict, fragment: str):
        with self.assertRaises(tq.QualificationError) as raised:
            tq.validate_input_profile(document)
        self.assertIn(fragment, str(raised.exception))

    def test_device_guid_and_name_hint_length_limits_are_inclusive(self):
        """A profile written by a tool may use the full documented lengths; one more character is refused."""
        doc = self._doc()
        doc["device"]["guid"] = "g" * tq.INPUT_GUID_MAX_LENGTH
        doc["device"]["name_hint"] = "n" * tq.INPUT_NAME_HINT_MAX_LENGTH
        tq.validate_input_profile(doc)
        doc["device"]["guid"] = "g" * (tq.INPUT_GUID_MAX_LENGTH + 1)
        self._refused(doc, "$.device.guid")
        doc["device"]["guid"] = "g"
        doc["device"]["name_hint"] = "n" * (tq.INPUT_NAME_HINT_MAX_LENGTH + 1)
        self._refused(doc, "$.device.name_hint")
        doc["device"]["name_hint"] = 5
        self._refused(doc, "$.device.name_hint")

    def test_unknown_calibration_field_is_refused(self):
        """A misspelt calibration field is named instead of silently ignored."""
        doc = self._doc()
        doc["calibration"]["trigger_treshold"] = 10
        self._refused(doc, "trigger_treshold")

    def test_trigger_rest_and_extreme_are_range_checked_when_present(self):
        """The optional trigger calibration values must fit the signed 16-bit range the runtime reads."""
        for key, bad in (("trigger_rest", 40000), ("trigger_extreme", -40000)):
            with self.subTest(key=key):
                doc = self._doc()
                doc["calibration"][key] = bad
                self._refused(doc, key)
                doc["calibration"][key] = tq.INT16_MAX
                tq.validate_input_profile(doc)

    def test_both_analog_axes_are_required(self):
        """A profile without one stick axis is a named refusal, never an unhandled lookup error."""
        for axis in tq.PSP_AXES:
            with self.subTest(axis=axis):
                doc = self._doc()
                del doc["calibration"][axis]
                self._refused(doc, f"$.calibration.{axis}")

    def test_numbers_must_be_real_integers_not_booleans_or_floats(self):
        """JSON true and 2.0 compare equal to integers in Python, but the runtime parses neither as one."""
        doc = self._doc()
        doc["calibration"]["trigger_threshold"] = True
        self._refused(doc, "trigger_threshold")
        for bad in (2.0, True):
            with self.subTest(schema_version=bad):
                doc = self._doc()
                doc["schema_version"] = bad
                self._refused(doc, "schema_version 2")

    def test_axis_deadzones_must_not_be_negative(self):
        """A negative deadzone is outside the runtime's accepted range."""
        for key in ("deadzone_inner", "deadzone_outer"):
            with self.subTest(key=key):
                doc = self._doc()
                doc["calibration"]["analog_x"][key] = -1
                self._refused(doc, key)

    def test_axis_rest_may_sit_on_either_calibrated_end(self):
        """A stick whose resting value is its minimum or maximum (a trigger-like axis) is valid."""
        for rest in (-1000, 1000):
            with self.subTest(rest=rest):
                doc = self._doc()
                axis = doc["calibration"]["analog_x"]
                axis.update({"min_val": -1000, "max_val": 1000, "rest": rest})
                tq.validate_input_profile(doc)

    def test_binding_entry_with_an_unknown_field_is_refused(self):
        """Only control/action, primary and secondary exist; anything else is a typo to report."""
        doc = self._doc()
        doc["psp_bindings"][10]["tertiary"] = "none"
        self._refused(doc, "tertiary")

    def test_none_is_accepted_in_any_letter_case(self):
        """The runtime compares "none" case-insensitively, so the validator must too."""
        doc = self._doc()
        doc["psp_bindings"][12]["primary"] = "NONE"
        doc["psp_bindings"][13]["primary"] = "None"
        tq.validate_input_profile(doc)

    def test_threshold_digits_must_be_ascii(self):
        """Full-width digits satisfy str.isdigit and int(), but the runtime parser reads ASCII digits only."""
        doc = self._doc()
        doc["psp_bindings"][2]["secondary"] = "+rightx@\uff12\uff10"
        self._refused(doc, "needs a threshold")

    def test_stick_directions_are_distinct_sources_but_thresholds_share_one(self):
        """+rightx and -rightx may drive different controls; -rightx@N and -rightx are the same source."""
        doc = self._doc()
        doc["psp_bindings"][2]["secondary"] = "+rightx"
        doc["psp_bindings"][3]["secondary"] = "-rightx"
        tq.validate_input_profile(doc)
        doc["psp_bindings"][2]["secondary"] = "-rightx@100"
        self._refused(doc, "bound to both 'up' and 'right'")

    def test_one_control_may_repeat_its_own_source_in_both_slots(self):
        """Primary and secondary of the same control naming one input is not a two-owner conflict."""
        doc = self._doc()
        doc["psp_bindings"][10]["secondary"] = doc["psp_bindings"][10]["primary"]
        tq.validate_input_profile(doc)


class StagingContractTests(unittest.TestCase):
    """Manifest and staging checks that a title author relies on to learn what is missing."""

    def test_schema_contract_problems_are_reported(self):
        """A schema that drifts from the validator is named, for each of the three comparisons."""
        schema = tq.load_public_json(tq.MANIFEST_SCHEMA)
        cases = {
            "requires a key": {**schema, "required": [*schema.get("required", []), "bogus_key"]},
            "does not admit every public manifest kind": {
                **schema, "properties": {**schema["properties"], "kind": {"enum": ["retail"]}}},
            "properties differ": {**schema, "properties": {**schema["properties"], "extra": {}}},
        }
        for fragment, drifted in cases.items():
            with self.subTest(fragment=fragment), mock.patch.object(tq, "load_public_json", return_value=drifted):
                problems = tq.manifest_schema_problems()
                self.assertTrue(any(fragment in problem for problem in problems), problems)

    def test_guest_prx_module_needs_a_module_dir(self):
        """A declared guest module with nowhere to load it from is refused before any build."""
        manifest = _public_manifest()
        manifest["modules"] = [{"role": "guest-prx"}]
        self.assertTrue(any("module_dir" in p for p in tq.declared_path_problems(manifest)))
        manifest["filesystem"]["module_dir"] = "tests/fixtures/display_smoke"
        self.assertEqual(tq.declared_path_problems(manifest), [])

    def test_staged_executable_prefers_the_platform_name(self):
        """The Windows player probes <id>.exe and the POSIX player <id>; the report names the file looked for."""
        with tempfile.TemporaryDirectory(prefix="tq-staged-") as temp:
            root = Path(temp)
            base = root / TITLE_ID / TITLE_ID
            base.parent.mkdir(parents=True)
            with mock.patch.object(tq.os, "name", "nt"):
                self.assertEqual(tq.staged_executable(root, TITLE_ID).name, TITLE_ID + ".exe")
                base.with_name(TITLE_ID + ".exe").write_bytes(b"x")
                self.assertEqual(tq.staged_executable(root, TITLE_ID), base.with_name(TITLE_ID + ".exe"))
            with mock.patch.object(tq.os, "name", "posix"):
                self.assertEqual(tq.staged_executable(root, TITLE_ID), base)

    def test_required_build_names_each_missing_declared_input(self):
        """With a build required, a missing data directory, module directory, header or executable is named."""
        manifest = {"id": TITLE_ID, "filesystem": {
            "data_root": "data", "module_dir": "mods", "psp_header": "hdr.bin", "executable": "game.elf"}}
        with tempfile.TemporaryDirectory(prefix="tq-declared-") as temp:
            root = Path(temp)
            build_root = root / "build"
            problems = tq.staging_problems(manifest, runtime_root=root, build_root=build_root, require_build=True)
            for key in ("data_root", "module_dir", "psp_header", "executable"):
                self.assertTrue(any(f"filesystem.{key}" in p for p in problems), (key, problems))
            self.assertTrue(any("not a directory" in p and "data_root" in p for p in problems), problems)
            self.assertTrue(any("is missing" in p and "executable" in p for p in problems), problems)
            self.assertEqual(tq.staging_problems(
                manifest, runtime_root=root, build_root=build_root, require_build=False), [])

    def test_public_json_larger_than_the_limit_is_refused(self):
        """A public document over the size limit is refused, however well-formed."""
        with tempfile.TemporaryDirectory(prefix="tq-big-") as temp:
            path = Path(temp) / "big.json"
            path.write_text(json.dumps({"pad": "x" * (title_manifest.PUBLIC_MANIFEST_MAX_BYTES + 1)}), encoding="utf-8")
            with self.assertRaises(tq.QualificationError) as raised:
                tq.load_public_json(path)
        self.assertIn("limit", str(raised.exception))

    def test_only_a_retail_kind_counts_as_a_checked_in_retail_manifest(self):
        """The default validate run skips exactly the retail manifests, and nothing unreadable."""
        with tempfile.TemporaryDirectory(prefix="tq-kind-") as temp:
            root = Path(temp)
            cases = {"retail": True, "homebrew": False, "synthetic": False}
            for kind, expected in cases.items():
                path = root / f"{kind}.json"
                path.write_text(json.dumps({"kind": kind}), encoding="utf-8")
                self.assertIs(tq._is_checked_in_retail(path), expected, kind)
            (root / "list.json").write_text("[]", encoding="utf-8")
            (root / "bad.json").write_text("{", encoding="utf-8")
            for name in ("list.json", "bad.json", "absent.json"):
                self.assertIs(tq._is_checked_in_retail(root / name), False, name)


class SpawnedRuntimeTests(unittest.TestCase):
    """The launch passes only for the title the player says it spawned, so the parse must not guess."""

    def test_spawned_title_is_the_directory_that_matches_its_executable_stem(self):
        line = "[PLAYER] Spawning runtime: "
        cases = (
            (line + "C:\\path\\build\\t1\\t1.exe (ISO: x)", "t1"),
            (line + "/path/build/t1/t1", "t1"),
            (line + "/path/build/T1/T1.EXE", "T1"),
            (line + "/path/build/t1/other.exe", None),
            (line + "t1.exe", None),
            ("log noise " + line + "/path/build/t1/t1", None),
            ("no spawn line here", None),
        )
        for output, expected in cases:
            with self.subTest(output=output):
                self.assertEqual(tq._spawned_runtime_title(output), expected)


class FailureReportDetailTests(unittest.TestCase):
    """Report fields that sweeps and triage read: classes, issue links and measured durations."""

    def _report(self, output: str, returncode: int | None = 0, **kwargs) -> dict:
        report: dict = tq.launch_report(
            title=_public_manifest(), output=output, returncode=returncode,
            timed_out=kwargs.pop("timed_out", False), duration_ms=kwargs.pop("duration_ms", 10), **kwargs)
        return report

    def test_launch_failures_have_no_unrelated_issue(self):
        """A launch failure alone does not identify a known cause."""
        reports = {
            "timeout": self._report("", None, timed_out=True),
            "nonzero": self._report(_pass_output(exit_code=3), 3),
            "no-frames": self._report(_pass_output(submissions=0)),
            "staging": tq.staging_failure_report(),
        }
        for name, report in reports.items():
            with self.subTest(name=name):
                self.assertEqual(report["issue_numbers"], [])

    def test_nonzero_exit_failure_classes_follow_the_output_kind(self):
        """A video-less host and an uncompiled entry are told apart from a plain launch failure."""
        cases = (
            ("No available video device\n", "HEADLESS_UNAVAILABLE"),
            ("no recompiled function at entry 0x08810000\n", "ENTRY_NOT_COMPILED"),
            ("something else\n", "LAUNCH_FAILED"),
        )
        for output, failure in cases:
            with self.subTest(failure=failure):
                report = self._report(output, 1)
                nk_cli.validate_bringup_report(report)
                self.assertEqual(report["failure_class"], failure)

    def test_inspect_duration_is_recorded_in_launch_and_staging_reports(self):
        self.assertEqual(self._report(_pass_output(), inspect_duration_ms=7)["stages"]["inspect"],
                         {"status": "PASS", "duration_ms": 7})
        self.assertEqual(tq.staging_failure_report(inspect_duration_ms=7)["stages"]["inspect"],
                         {"status": "FAIL", "duration_ms": 7})

    def test_a_report_the_schema_rejects_is_not_written(self):
        """write_report refuses a malformed report and leaves no file for a later run to trust."""
        report = nk_cli.new_bringup_report()
        report["failure_class"] = "NOT_A_FAILURE_CLASS"
        with tempfile.TemporaryDirectory(prefix="tq-write-") as temp:
            path = Path(temp) / "sub" / tq.REPORT_NAME
            with self.assertRaises(ValueError):
                tq.write_report(report, path)
            self.assertFalse(path.exists())


class ChildProcessSandboxTests(unittest.TestCase):
    """What the launched player sees: its command line, environment and captured output."""

    def test_child_environment_drops_every_flight_variable_and_sets_present_trace(self):
        base = {"SR_FLIGHT_OUTPUT": "C:/out", "SR_FLIGHT_RECORDER": "1", "KEEP": "yes"}
        with tempfile.TemporaryDirectory(prefix="tq-env2-") as temp:
            env = tq.child_environment(base, Path(temp))
        self.assertNotIn("SR_FLIGHT_OUTPUT", env)
        self.assertNotIn("SR_FLIGHT_RECORDER", env)
        self.assertEqual(env["KEEP"], "yes")
        self.assertEqual(env["SR_PRESENT_TRACE"], "1")

    def test_launch_command_carries_runtime_root_and_launch_index(self):
        """The player resolves the staged title from --runtime-root and the sample from --launch-index."""
        with tempfile.TemporaryDirectory(prefix="tq-cmd2-") as temp:
            command = tq.launch_command(Path("player"), Path(temp), Path(temp) / "rt", 7)
        self.assertIn(f"--runtime-root={Path(temp) / 'rt'}", command)
        self.assertIn("--launch-index=7", command)
        self.assertEqual(command[0], "player")

    def _run(self, code: str, sandbox: Path):
        with mock.patch.object(tq, "launch_command", return_value=[sys.executable, "-c", code]):
            return tq.run_player(Path(sys.executable), sandbox, ROOT, 1, timeout_seconds=30)

    def test_player_runs_in_the_sandboxed_environment_and_output_merges_stderr(self):
        """The real child gets the sandbox environment, and its error output is kept with its output."""
        code = ("import os, sys; print(os.environ['LOCALAPPDATA']); print(os.environ['SR_VIDEO']); "
                "print('ERRTEXT', file=sys.stderr)")
        with tempfile.TemporaryDirectory(prefix="tq-run-") as temp:
            returncode, output, timed_out, _ = self._run(code, Path(temp))
            self.assertIn(str(Path(temp) / "localappdata"), output)
        self.assertEqual(returncode, 0)
        self.assertFalse(timed_out)
        self.assertIn("offscreen", output)
        self.assertIn("ERRTEXT", output)

    def test_undecodable_player_output_is_kept_not_fatal(self):
        """A player that prints a stray non-UTF-8 byte must still produce a report."""
        code = "import sys; sys.stdout.buffer.write(b'before\\xffafter\\n')"
        with tempfile.TemporaryDirectory(prefix="tq-bytes-") as temp:
            returncode, output, _, _ = self._run(code, Path(temp))
        self.assertEqual(returncode, 0)
        self.assertIn("before", output)
        self.assertIn("after", output)

    def test_output_is_still_collected_for_a_bounded_time_after_the_tree_is_stopped(self):
        fake = mock.Mock(pid=4242, returncode=None)
        fake.communicate.side_effect = [
            tq.subprocess.TimeoutExpired(cmd="player", timeout=2), ("tail", None)]
        with tempfile.TemporaryDirectory(prefix="tq-drain-") as temp, \
                mock.patch.object(tq.subprocess, "Popen", return_value=fake), \
                mock.patch.object(tq, "_stop_process_tree"):
            _, output, timed_out, _ = tq.run_player(Path("player"), Path(temp), ROOT, 1, timeout_seconds=2)
        self.assertEqual(output, "tail")
        self.assertTrue(timed_out)
        first, drain = fake.communicate.call_args_list
        self.assertEqual(first, mock.call(timeout=2))
        # The drain after the stop is bounded; its exact length is not a contract.
        self.assertGreater(drain.kwargs.get("timeout") or 0, 0)


class BuildEvidenceFieldTests(unittest.TestCase):
    """Every field of the recorded build evidence is checked, so a hand-edited report cannot pass."""

    def _tree(self, temp: str):
        root = Path(temp)
        artifact = tq.staged_executable(root, TITLE_ID)
        artifact.parent.mkdir(parents=True)
        artifact.write_bytes(b"fresh build")
        report = tq.staging_failure_report()
        report["build_evidence"] = tq.build_evidence(root, TITLE_ID, "gcc:" + "b" * 64, "a" * 40)
        report["stages"]["compile"] = {"status": "PASS", "duration_ms": 1}
        return root, report

    def test_build_evidence_requires_an_artifact(self):
        with tempfile.TemporaryDirectory(prefix="tq-noart-") as temp:
            with self.assertRaises(tq.QualificationError) as raised:
                tq.build_evidence(Path(temp), TITLE_ID, "gcc:" + "b" * 64, "a" * 40)
        self.assertIn("BUILD_ARTIFACT_MISSING", str(raised.exception))

    def test_evidence_records_the_artifact_digest(self):
        with tempfile.TemporaryDirectory(prefix="tq-digest-") as temp:
            _, report = self._tree(temp)
        self.assertEqual(report["build_evidence"]["artifact_sha256"], hashlib.sha256(b"fresh build").hexdigest())

    def test_package_cache_toolchain_identity(self):
        digest = "b" * 64
        driver = f"gcc:{digest}|version=14.2.0"
        tools = f"|cc1:{digest}|as:{digest}|ld:{digest}"
        with tempfile.TemporaryDirectory() as temp:
            root, report = self._tree(temp)
            evidence = report["build_evidence"]
            clang = f"clang:{digest}|version=18.0.3|version-line:{digest}|clang-18:{digest}|ld.lld:{digest}"
            evidence["compiler_identity"] = clang
            tq.verify_build_evidence(report, root)
            for invalid in (driver + f"|cc1:{digest}", driver + f"|cc1:{digest}|as:{digest}",
                            driver.replace("14.2.0", "unavailable") + tools,
                            driver + tools.replace("|as:", "|other:"), clang.rsplit("|", 1)[0],
                            clang.replace(f"|version-line:{digest}", ""),
                            driver, driver + tools[:-1], driver + tools.replace(f"as:{digest}", "as:unavailable"),
                            driver.replace("14.2.0", "") + tools, driver + tools.replace("as:", ":")):
                with self.subTest(invalid=invalid), self.assertRaisesRegex(tq.QualificationError, "BUILD_EVIDENCE_INVALID"):
                    evidence["compiler_identity"] = invalid
                    tq.verify_build_evidence(report, root)
            evidence["compiler_identity"] = driver + tools
            tq.verify_build_evidence(report, root)

    def test_each_evidence_field_is_checked(self):
        mutations = {
            "command": lambda r: r["build_evidence"].update(command="make display-smoke player"),
            "title_id": lambda r: r["build_evidence"].update(title_id="other-v1"),
            "short revision": lambda r: r["build_evidence"].update(source_revision="a" * 39),
            "long revision": lambda r: r["build_evidence"].update(source_revision="a" * 65),
            "uppercase revision": lambda r: r["build_evidence"].update(source_revision="A" * 40),
            "compiler without name": lambda r: r["build_evidence"].update(compiler_identity=":" + "b" * 64),
            "compiler with extra colon": lambda r: r["build_evidence"].update(compiler_identity="a:b:" + "b" * 64),
            "compile result": lambda r: r["build_evidence"].update(compile_result="FAIL"),
            "compile stage": lambda r: r["stages"].update(compile={"status": "NOT_RUN", "duration_ms": 0}),
        }
        for name, mutate in mutations.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory(prefix="tq-field-") as temp:
                root, report = self._tree(temp)
                mutate(report)
                with self.assertRaises(tq.QualificationError) as raised:
                    tq.verify_build_evidence(report, root)
                self.assertIn("BUILD_EVIDENCE_INVALID", str(raised.exception))

    def test_a_sha256_repository_revision_is_accepted(self):
        with tempfile.TemporaryDirectory(prefix="tq-sha256-") as temp:
            root, report = self._tree(temp)
            report["build_evidence"]["source_revision"] = "a" * 64
            tq.verify_build_evidence(report, root)

    def test_missing_evidence_and_artifact_are_named(self):
        with tempfile.TemporaryDirectory(prefix="tq-named-") as temp:
            root, report = self._tree(temp)
            del report["build_evidence"]
            with self.assertRaises(tq.QualificationError) as raised:
                tq.verify_build_evidence(report, root)
            self.assertIn("BUILD_EVIDENCE_MISSING", str(raised.exception))
        with tempfile.TemporaryDirectory(prefix="tq-named2-") as temp:
            root, report = self._tree(temp)
            tq.staged_executable(root, TITLE_ID).unlink()
            with self.assertRaises(tq.QualificationError) as raised:
                tq.verify_build_evidence(report, root)
            self.assertIn("BUILD_ARTIFACT_MISSING", str(raised.exception))
        with tempfile.TemporaryDirectory(prefix="tq-named3-") as temp:
            root, report = self._tree(temp)
            tq.staged_executable(root, TITLE_ID).write_bytes(b"swapped")
            with self.assertRaises(tq.QualificationError) as raised:
                tq.verify_build_evidence(report, root)
            self.assertIn("BUILD_ARTIFACT_MISMATCH", str(raised.exception))


class RunSmokeStepTests(unittest.TestCase):
    """The order and effects of run_smoke's steps: what is refused first, what is written, what is checked."""

    @staticmethod
    def _staged(temp: str):
        build_root = Path(temp) / "build"
        candidate = tq.staged_executable(build_root, TITLE_ID)
        candidate.parent.mkdir(parents=True)
        candidate.write_bytes(b"staged artifact")
        player = Path(temp) / "player"
        player.write_bytes(b"player")
        return build_root, player

    def test_an_invalid_input_profile_is_refused_before_launch(self):
        with tempfile.TemporaryDirectory(prefix="tq-badprof-") as temp:
            build_root, player = self._staged(temp)
            profile = tq.load_public_json(PROFILE)
            profile["schema_version"] = 1
            bad = Path(temp) / "profile.json"
            bad.write_text(json.dumps(profile), encoding="utf-8")
            with mock.patch.object(tq, "run_player") as run_player:
                with self.assertRaises(tq.QualificationError) as raised:
                    tq.run_smoke(DISPLAY_SMOKE, build_root=build_root, input_profile=bad, player=player)
            run_player.assert_not_called()
        self.assertIn("schema_version", str(raised.exception))

    def test_a_declared_disc_image_is_refused_before_launch(self):
        manifest = _public_manifest()
        manifest["filesystem"]["disc_image"] = "GAME.ISO"
        with tempfile.TemporaryDirectory(prefix="tq-disc-") as temp:
            build_root, player = self._staged(temp)
            with mock.patch.object(tq, "load_public_manifest", return_value=manifest), \
                    mock.patch.object(tq, "run_player") as run_player:
                with self.assertRaises(tq.QualificationError) as raised:
                    tq.run_smoke(DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE, player=player)
            run_player.assert_not_called()
        self.assertIn("disc_image", str(raised.exception))

    def test_a_missing_native_player_is_refused_without_a_report(self):
        with tempfile.TemporaryDirectory(prefix="tq-noplayer-") as temp:
            build_root, _ = self._staged(temp)
            with self.assertRaises(tq.QualificationError) as raised:
                tq.run_smoke(DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE,
                             player=Path(temp) / "absent-player")
            self.assertFalse((build_root / TITLE_ID / "title-qualification" / tq.REPORT_NAME).exists())
        self.assertIn("native player is not built", str(raised.exception))

    def test_the_run_launches_the_surface_index_and_keeps_the_player_output(self):
        with tempfile.TemporaryDirectory(prefix="tq-log-") as temp:
            build_root, player = self._staged(temp)
            output = _pass_output()
            with mock.patch.object(tq, "run_player", return_value=(0, output, False, 5)) as run_player:
                tq.run_smoke(DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE, player=player)
            log = build_root / TITLE_ID / "title-qualification" / tq.OUTPUT_LOG_NAME
            self.assertEqual(log.read_text(encoding="utf-8"), output)
        self.assertEqual(run_player.call_args.args[3], tq.PUBLIC_LAUNCH_SURFACES[TITLE_ID]["launch_index"])
        self.assertEqual(run_player.call_args.args[3], 1)

    def test_missing_or_external_game_log_cannot_supply_a_frame(self):
        with tempfile.TemporaryDirectory(prefix="tq-stale-") as temp:
            build_root, player = self._staged(temp)
            stale = Path(temp) / "old.log"
            stale.write_text(_pass_output(), encoding="utf-8")
            for external in (False, True):
                def launch(player, sandbox, *args, external=external):
                    log = stale if external else sandbox / "missing.log"
                    output = "".join(_pass_output().splitlines(keepends=True)[:2])
                    return 0, output + f"[PLAYER] Game output kept in {log}\n", False, 5

                with self.subTest(external=external), mock.patch.object(tq, "run_player", side_effect=launch):
                    code, _, report = tq.run_smoke(
                        DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE, player=player)
                    self.assertEqual(code, 1)
                    self.assertEqual(report["failure_class"], "DISPLAY_PROGRESS_UNVERIFIED")

    def test_a_failed_launch_exits_one_with_its_report(self):
        with tempfile.TemporaryDirectory(prefix="tq-failrun-") as temp:
            build_root, player = self._staged(temp)
            with mock.patch.object(tq, "run_player", return_value=(3, _pass_output(exit_code=3), False, 5)):
                status, report_path, report = tq.run_smoke(
                    DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE, player=player)
            self.assertTrue(report_path.is_file())
        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "LAUNCH_FAILED")

    def test_build_evidence_is_recorded_with_the_compile_duration_and_verified(self):
        with tempfile.TemporaryDirectory(prefix="tq-evid-") as temp:
            build_root, player = self._staged(temp)
            evidence = tq.build_evidence(build_root, TITLE_ID, "gcc:" + "b" * 64, "a" * 40)
            with mock.patch.object(tq, "run_player", return_value=(0, _pass_output(), False, 5)):
                status, report_path, report = tq.run_smoke(
                    DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE, player=player,
                    evidence=evidence, compile_duration_ms=42)
            written = json.loads(report_path.read_text(encoding="utf-8"))
        self.assertEqual(status, 0)
        self.assertEqual(written["stages"]["compile"], {"status": "PASS", "duration_ms": 42})
        self.assertEqual(written["build_evidence"], evidence)
        self.assertEqual(report["build_evidence"], evidence)

    def test_tampered_evidence_stops_the_run_before_any_report_is_written(self):
        with tempfile.TemporaryDirectory(prefix="tq-tamper-") as temp:
            build_root, player = self._staged(temp)
            evidence = tq.build_evidence(build_root, TITLE_ID, "gcc:" + "b" * 64, "a" * 40)
            evidence["artifact_sha256"] = "0" * 64
            with mock.patch.object(tq, "run_player", return_value=(0, _pass_output(), False, 5)):
                with self.assertRaises(tq.QualificationError) as raised:
                    tq.run_smoke(DISPLAY_SMOKE, build_root=build_root, input_profile=PROFILE,
                                 player=player, evidence=evidence)
            self.assertFalse((build_root / TITLE_ID / "title-qualification" / tq.REPORT_NAME).exists())
        self.assertIn("BUILD_ARTIFACT_MISMATCH", str(raised.exception))


class BuildSmokeStepTests(unittest.TestCase):
    """The build-smoke refusals and the stale-artifact cleanup that make its evidence trustworthy."""

    def _args(self, root: Path):
        player = root / "player"
        player.write_bytes(b"player")
        return tq.build_parser().parse_args(["--build-root", str(root), "build-smoke", "--player", str(player)])

    @staticmethod
    def _git(cmd, **kwargs):
        return "" if "status" in cmd else "a" * 40

    def test_unavailable_compiler_is_refused_before_building(self):
        for identity in ("gcc:unavailable", "gcc:" + "b" * 64 + "|version=14.2.0|cc1:" + "c" * 64):
            with self.subTest(identity=identity):
                self._assert_refused_before_build(identity)

    def _assert_refused_before_build(self, identity):
        with tempfile.TemporaryDirectory(prefix="tq-nocc-") as temp:
            args = self._args(Path(temp))
            out = io.StringIO()
            with mock.patch.object(tq.subprocess, "check_output", side_effect=self._git), \
                    mock.patch.object(tq.subprocess, "run") as run, \
                    mock.patch.object(tq, "compiler_identity", return_value=identity), \
                    contextlib.redirect_stdout(out):
                self.assertEqual(tq.cmd_build_smoke(args), 2)
            run.assert_not_called()
        self.assertIn("BUILD_COMPILER_UNAVAILABLE", out.getvalue())

    def test_failed_make_is_refused_with_its_exit_code(self):
        with tempfile.TemporaryDirectory(prefix="tq-makefail-") as temp:
            args = self._args(Path(temp))
            out = io.StringIO()
            with mock.patch.object(tq.subprocess, "check_output", side_effect=self._git), \
                    mock.patch.object(tq.subprocess, "run", return_value=mock.Mock(returncode=2)), \
                    mock.patch.object(tq, "compiler_identity", return_value="gcc:" + "b" * 64), \
                    mock.patch.object(tq, "run_player") as run_player, \
                    contextlib.redirect_stdout(out):
                self.assertEqual(tq.cmd_build_smoke(args), 2)
            run_player.assert_not_called()
        self.assertIn("BUILD_FAILED: exit 2", out.getvalue())

    def test_both_stale_artifact_names_are_removed_before_the_build(self):
        """A leftover <id> or <id>.exe from an earlier build must not be mistaken for the fresh one."""
        with tempfile.TemporaryDirectory(prefix="tq-stale-") as temp:
            root = Path(temp)
            base = root / TITLE_ID / TITLE_ID
            base.parent.mkdir(parents=True)
            base.write_bytes(b"stale")
            base.with_name(TITLE_ID + ".exe").write_bytes(b"stale")
            args = self._args(root)
            seen = []

            def compile_fixture(*a, **kw):
                seen.append((base.exists(), base.with_name(TITLE_ID + ".exe").exists()))
                tq.staged_executable(root, TITLE_ID).write_bytes(b"fresh")
                return mock.Mock(returncode=0)

            with mock.patch.object(tq.subprocess, "check_output", side_effect=self._git), \
                    mock.patch.object(tq.subprocess, "run", side_effect=compile_fixture), \
                    mock.patch.object(tq, "compiler_identity", return_value="gcc:" + "b" * 64), \
                    mock.patch.object(tq, "run_player", return_value=(0, _pass_output(), False, 1)):
                self.assertEqual(tq.cmd_build_smoke(args), 0)
        self.assertEqual(seen, [(False, False)])


class CommandOutputTests(unittest.TestCase):
    """What the validate and smoke commands print and return for the people and scripts reading them."""

    def test_smoke_line_shows_a_checkout_relative_report_path_and_the_checkpoint(self):
        failed = tq.launch_report(
            title=_public_manifest(), output=_pass_output(submissions=0), returncode=0,
            timed_out=False, duration_ms=1)
        passed = tq.launch_report(
            title=_public_manifest(), output=_pass_output(), returncode=0, timed_out=False, duration_ms=1)
        inside = ROOT / "build" / "x" / tq.REPORT_NAME
        with tempfile.TemporaryDirectory(prefix="tq-line-") as temp:
            outside = Path(temp) / tq.REPORT_NAME
            cases = ((1, inside, failed, "first_checkpoint=no", f"report=build/x/{tq.REPORT_NAME}"),
                     (0, outside, passed, "first_checkpoint=yes", f"report={outside}"))
            for status, path, report, checkpoint, location in cases:
                with self.subTest(checkpoint=checkpoint):
                    args = tq.build_parser().parse_args(["smoke", "--manifest", str(DISPLAY_SMOKE)])
                    out = io.StringIO()
                    with mock.patch.object(tq, "run_smoke", return_value=(status, path, report)), \
                            contextlib.redirect_stdout(out):
                        self.assertEqual(tq.cmd_smoke(args), status)
                    self.assertIn(checkpoint, out.getvalue())
                    self.assertIn(location, out.getvalue())
                    self.assertIn("status=" + ("PASS" if status == 0 else "FAIL"), out.getvalue())

    def test_main_resolves_the_build_root_to_an_absolute_path(self):
        seen = []

        def capture(args):
            seen.append(args.build_root)
            return 0

        with mock.patch.object(tq, "cmd_validate", side_effect=capture):
            self.assertEqual(tq.main(["--build-root", "relative-build", "validate"]), 0)
        self.assertEqual(seen, [(Path.cwd() / "relative-build").resolve()])

    def test_validate_checks_the_default_input_profiles(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = tq.main(["validate", "--manifest", str(DISPLAY_SMOKE)])
        self.assertEqual(status, 0, out.getvalue())
        self.assertIn("OK   input profile standard-gamepad.json", out.getvalue())

    def test_validate_prints_every_problem_of_a_failing_candidate(self):
        manifest = json.loads(DISPLAY_SMOKE.read_text(encoding="utf-8"))
        manifest["filesystem"]["data_root"] = "no/such/dir"
        with tempfile.TemporaryDirectory(prefix="tq-problems-") as temp:
            path = Path(temp) / "manifest.json"
            path.write_text(json.dumps(manifest), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                status = tq.main(["--build-root", str(Path(temp) / "build"), "validate",
                                  "--manifest", str(path), "--input-profile", str(PROFILE), "--require-build"])
        self.assertEqual(status, 2)
        lines = out.getvalue().splitlines()
        self.assertTrue(any(line.startswith("FAIL manifest manifest.json") and "data_root" in line
                            for line in lines), lines)
        self.assertTrue(any(line.startswith("     ") and "not built" in line for line in lines), lines)

    def test_validate_reports_bad_and_unverified_reports_without_crashing(self):
        """A hand-edited report fails validation by name: no evidence, or a schema-invalid document."""
        with tempfile.TemporaryDirectory(prefix="tq-reports-") as temp:
            no_evidence = Path(temp) / "no-evidence.json"
            tq.write_report(tq.staging_failure_report(), no_evidence)
            invalid = Path(temp) / "invalid.json"
            broken = nk_cli.new_bringup_report()
            broken["failure_class"] = "NOT_A_FAILURE_CLASS"
            invalid.write_text(json.dumps(broken), encoding="utf-8")
            for path, fragment in ((no_evidence, "BUILD_EVIDENCE_MISSING"), (invalid, "failure_class")):
                with self.subTest(report=path.name):
                    out = io.StringIO()
                    with contextlib.redirect_stdout(out):
                        status = tq.main(["--build-root", temp, "validate", "--manifest", str(DISPLAY_SMOKE),
                                          "--input-profile", str(PROFILE), "--report", str(path)])
                    self.assertEqual(status, 2, out.getvalue())
                    self.assertIn(f"FAIL report {path.name}", out.getvalue())
                    self.assertIn(fragment, out.getvalue())


_BUILT_FIXTURE = any(
    candidate.is_file()
    for candidate in (ROOT / "build" / TITLE_ID / f"{TITLE_ID}.exe", ROOT / "build" / TITLE_ID / TITLE_ID)
)


class PublicSmokeTests(unittest.TestCase):
    """Check both logs on Python shards and the native launch in a built tree."""

    def test_display_fixture_presents_a_first_checkpoint_and_exits_cleanly(self):
        with self.subTest(launch="split logs"), tempfile.TemporaryDirectory() as temp:
            build_root, player = RunSmokeStepTests._staged(temp)
            lines = _pass_output().splitlines(keepends=True)
            game = "".join(lines[2:-1])

            def launch(player, sandbox, *args):
                log = sandbox / "user-data" / "game output.log"
                log.write_text(game, encoding="utf-8")
                return 0, "".join(lines[:2] + lines[-1:]) + f"[PLAYER] Game output kept in {log}\n", False, 5

            with mock.patch.object(tq, "run_player", side_effect=launch):
                self._check_launch(build_root, player)
        # Both native jobs require title-qualification-smoke. Python-only shards have no player.
        if _BUILT_FIXTURE and (ROOT / "build" / tq.PLAYER_NAME).is_file():
            with self.subTest(launch="native player"):
                self._check_launch(ROOT / "build", ROOT / "build" / tq.PLAYER_NAME)

    def _check_launch(self, build_root, player):
        # A report or log left by an earlier launch must not pass for this one.
        output_dir = build_root / TITLE_ID / "title-qualification"
        report_path = output_dir / tq.REPORT_NAME
        log_path = output_dir / tq.OUTPUT_LOG_NAME

        def _mtime(path):
            return path.stat().st_mtime_ns if path.is_file() else None

        report_before, log_before = _mtime(report_path), _mtime(log_path)
        with contextlib.redirect_stdout(io.StringIO()):
            code = tq.main(["--build-root", str(build_root), "smoke", "--player", str(player),
                            "--manifest", str(DISPLAY_SMOKE)])
        self.assertTrue(report_path.is_file(), "the run did not write its report")
        self.assertTrue(log_path.is_file(), "the run did not write its log")
        self.assertNotEqual(_mtime(report_path), report_before, "the report is left over from an earlier run")
        self.assertNotEqual(_mtime(log_path), log_before, "the log is left over from an earlier run")
        report = json.loads(report_path.read_text(encoding="utf-8"))
        nk_cli.validate_bringup_report(report)
        self.assertEqual(code, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["presentation"]["status"], "FRAME_SUBMITTED")
        self.assertGreater(report["presentation"]["frame_submissions"], 0)
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        self.assertEqual(library_sweep._furthest_stage(report), "first presented frame")
        log = log_path.read_text(encoding="utf-8")
        self.assertIn("[PLAYER] Spawning runtime:", log)
        self.assertIn("phase=first_frame source=cpu", log)
        leftovers = [p.name for p in output_dir.iterdir() if p.name.startswith("title-qualification-")]
        self.assertEqual(leftovers, [], "the sandbox must be removed after the run")


if __name__ == "__main__":
    unittest.main()
