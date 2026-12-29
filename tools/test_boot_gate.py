# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

from __future__ import annotations

import contextlib
import io
import json
import re
from pathlib import Path
import sys
import tempfile
import unittest
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import boot_gate


ORDERED = (
    "image_loaded",
    "runtime_registered",
    "window_ready",
    "guest_start",
    "display_flip",
)


def event(phase: str, **fields: object) -> str:
    suffix = " ".join(f"{key}={value}" for key, value in fields.items())
    return f"BOOT_EVENT phase={phase}{(' ' + suffix) if suffix else ''}\n"


class BootGateTests(unittest.TestCase):
    def parse(self, lines: list[str], *, allow_present_only: bool = False) -> dict:
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "run.log"
            path.write_text("".join(lines), encoding="utf-8")
            returned: dict[str, Any] = boot_gate.parse_log(str(path), allow_present_only=allow_present_only)
            return returned

    def ordered_prefix(self) -> list[str]:
        return [event(phase) for phase in ORDERED]

    def test_each_required_phase_must_precede_the_first_frame(self) -> None:
        frame = event("first_frame", source="cpu", nonzero_pixels=1)
        for missing in ORDERED:
            with self.subTest(missing=missing):
                result = self.parse([event(phase) for phase in ORDERED if phase != missing] + [frame])
                self.assertFalse(result["ok"])
                self.assertIn("milestones-incomplete-or-out-of-order", result["disqualifyingReasons"])
        result = self.parse(self.ordered_prefix()[:-1] + [frame, event("display_flip")])
        self.assertFalse(result["ok"])
        self.assertIn("milestones-incomplete-or-out-of-order", result["disqualifyingReasons"])

    def test_cpu_nonblank_ordered_fault_free_run_passes(self) -> None:
        result = self.parse(self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels="0x20")])
        self.assertTrue(result["ok"])
        self.assertTrue(result["sequenceOk"])
        self.assertEqual(result["frameEvidence"], "content-validated")
        self.assertEqual(result["faultCount"], 0)
        self.assertEqual(result["disqualifyingReasons"], [])

    def test_gpu_nonblank_measurement_is_content_validated(self) -> None:
        result = self.parse(self.ordered_prefix() + [event("first_frame", source="gpu", nonzero_pixels=5)])
        self.assertTrue(result["ok"])
        self.assertEqual(result["frameEvidence"], "content-validated")

    def test_invalid_pixel_count_cannot_pass_with_other_frame_evidence(self) -> None:
        for count in (-1, "invalid"):
            with self.subTest(nonzero_pixels=count):
                result = self.parse(
                    self.ordered_prefix()
                    + [event("first_frame", source="gpu", nonzero_pixels=count),
                       event("first_content", vblank=300, brightest=32)],
                    allow_present_only=True,
                )
                self.assertFalse(result["ok"])
                self.assertIn("disqualifying-fault", result["disqualifyingReasons"])
                self.assertEqual(len(result["faults"]), 1)

    def test_present_only_does_not_accept_a_blank_cpu_frame(self) -> None:
        result = self.parse(
            self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=0)],
            allow_present_only=True,
        )
        self.assertFalse(result["ok"])
        self.assertIn("frame-content-unvalidated", result["disqualifyingReasons"])

    def test_fault_markers_override_an_ordered_nonblank_frame(self) -> None:
        for line in ("MEM OOR: synthetic access\n", "Unhandled synthetic event\n"):
            with self.subTest(line=line):
                result = self.parse(
                    self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=1), line]
                )
                self.assertFalse(result["ok"])
                self.assertIn("disqualifying-fault", result["disqualifyingReasons"])

    def test_corrupt_host_open_overrides_an_ordered_nonblank_frame(self) -> None:
        for char in ("\x03", "\ufffd"):
            with self.subTest(character=char):
                result = self.parse(
                    self.ordered_prefix()
                    + [event("first_frame", source="cpu", nonzero_pixels=1), f"Open(host0:{char})\n"]
                )
                self.assertFalse(result["ok"])
                self.assertIn("malformed-host-path", result["disqualifyingReasons"])

    def test_offscreen_presenter_uses_window_ready_as_generic_presenter_milestone(self) -> None:
        lines = [
            event("image_loaded"),
            event("runtime_registered"),
            event("window_ready", backend="offscreen"),
            event("guest_start"),
            event("display_flip"),
            event("first_frame", source="cpu", nonzero_pixels=1),
        ]
        result = self.parse(lines)
        self.assertTrue(result["ok"])
        self.assertTrue(result["sequenceOk"])
        self.assertTrue(result["reached"]["window_ready"])
        window_ready = next(
            event for event in result["events"] if event.get("phase") == "window_ready"
        )
        self.assertEqual(window_ready.get("backend"), "offscreen")

    def test_out_of_order_phases_fail_even_when_all_are_present(self) -> None:
        phases = ["image_loaded", "runtime_registered", "guest_start", "window_ready", "display_flip"]
        result = self.parse([event(phase) for phase in phases] + [event("first_frame", nonzero_pixels=1)])
        self.assertFalse(result["ok"])
        self.assertTrue(all(result["reached"].values()))
        self.assertFalse(result["sequenceOk"])
        self.assertIn("milestones-incomplete-or-out-of-order", result["disqualifyingReasons"])

    def test_ace_mode_run_is_never_boot_evidence(self) -> None:
        # An Ace Mode run (src/rt/ace.h) is enhanced, so a clean boot still fails (C6).
        stamp = "ACE_MODE: on (af=16, text=on, readout=off, notice=on, wide=off, smooth=off, sas=off, tess=off, twin=off)\n"
        result = self.parse(
            [stamp] + self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]
        )
        self.assertFalse(result["ok"])
        self.assertTrue(result["aceMode"])
        self.assertEqual(result["disqualifyingReasons"], ["ace-mode-run"])
        # A refused line means the run was authentic.
        refused = self.parse(
            ["ACE_MODE: refused (unknown key)\n"] + self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=9)]
        )
        self.assertTrue(refused["ok"])
        self.assertFalse(refused["aceMode"])
        # SR_QUIET silences stderr; the boot-event file alone still says Ace was on.
        events_only = self.parse(
            [event("ace_mode", on=1)] + self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=9)]
        )
        self.assertFalse(events_only["ok"])
        self.assertEqual(events_only["disqualifyingReasons"], ["ace-mode-run"])

    def test_library_survey_run_is_never_boot_evidence(self) -> None:
        # tools/library_survey.py stamps the first line of its run log (#4011).
        clean = self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]
        self.assertTrue(self.parse(clean)["ok"])
        result = self.parse(["LIBRARY_SURVEY: on (developer survey, never evidence)\n"] + clean)
        self.assertFalse(result["ok"])
        self.assertTrue(result["librarySurvey"])
        self.assertEqual(result["disqualifyingReasons"], ["library-survey-run"])

    def test_direct_timing_package_run_is_never_boot_evidence(self) -> None:
        # A runtime started with SR_EXPERIMENTAL_60HZ=1 runs a timing package's rewritten game
        # logic with no Ace line (#3946). The generated startup says so in the producer's
        # timing_package record (src/core/nk_shared_helpers.c) and in the runtime's
        # timing_active event (src/rt/hle_route.c); either one refuses a clean boot.
        clean_tail = [event("first_frame", source="cpu", nonzero_pixels=9)]

        def observed(mode: str, declaration: str) -> str:
            digest = "-" if declaration == "-" else "c" * 64
            return (f"BOOT_EVENT phase=timing_package mode={mode} disc_id=TEST30340 disc_version=1.00 "
                    f"executable_sha256={'a' * 64} declaration_id={declaration} "
                    f"declaration_sha256={digest} symbol_map_sha256={digest}\n")

        timing = self.parse([observed("timing", "synth.timing.60hz")] + self.ordered_prefix() + clean_tail)
        self.assertFalse(timing["ok"])
        self.assertTrue(timing["timingPackage"])
        self.assertFalse(timing["aceMode"])
        self.assertEqual(timing["disqualifyingReasons"], ["timing-package-run"])
        active = self.parse(self.ordered_prefix()[:2] + [event("timing_active", package="synth.timing.60hz")]
                            + self.ordered_prefix()[2:] + clean_tail)
        self.assertFalse(active["ok"])
        self.assertTrue(active["timingPackage"])
        self.assertEqual(active["disqualifyingReasons"], ["timing-package-run"])
        # Stock controls: a timing build launched with the switch off, and a build with no
        # declaration, both observe mode=stock and stay eligible, as does a log with neither.
        for stock in ([observed("stock", "synth.timing.60hz")], [observed("stock", "-")], []):
            with self.subTest(stock=stock):
                result = self.parse(stock + self.ordered_prefix() + clean_tail)
                self.assertTrue(result["ok"], result["disqualifyingReasons"])
                self.assertFalse(result["timingPackage"])

    def test_a_port_menu_is_never_boot_evidence(self) -> None:
        boot = self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]
        result = self.parse([event("port_menu")] + boot)
        self.assertFalse(result["ok"])
        self.assertEqual(result["disqualifyingReasons"], ["port-menu-run"])

    def test_applied_cheats_are_never_boot_evidence(self) -> None:
        boot = self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]
        for prior in ([], ["CHEATS: cheats.ini: 0 on, 1 refused, 0 off, 0 for other discs\n"],
                      ["CHEATS: cheats.ini: 1 on, 0 refused, 0 off, 0 for other discs\n"],
                      # A run whose cheats were all refused shows the marker too.
                      ["CHEATS: cheats.ini: 0 on, 1 refused, 0 off, 0 for other discs\n",
                       event("cheats_marker_drawn")]):
            with self.subTest(prior=prior):
                self.assertTrue(self.parse(prior + boot)["ok"])
        result = self.parse(boot + [event("cheats_applied")])
        self.assertFalse(result["ok"])
        self.assertTrue(result["cheatsApplied"])
        self.assertEqual(result["disqualifyingReasons"], ["cheats-applied-run"])

    def test_a_run_with_mods_on_is_never_boot_evidence(self) -> None:
        # src/rt/iso_mods.c says once at the start which mods are on (#6047).
        boot = self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]
        for prior in ("DISC_MODS: 'better text' is left out: it has no files\n",
                      "DISC_MODS: off for this run: Online play is on\n"):
            with self.subTest(prior=prior):
                result = self.parse([prior] + boot)
                self.assertTrue(result["ok"], result["disqualifyingReasons"])
                self.assertFalse(result["mods"])
        result = self.parse(["[00:01] DISC_MODS: on: 1 mod, 2 files in place of the disc's\n"] + boot)
        self.assertFalse(result["ok"])
        self.assertTrue(result["mods"])
        self.assertEqual(result["disqualifyingReasons"], ["mods-run"])

    def test_present_upscale_run_is_never_boot_evidence(self) -> None:
        # SR_PRESENT_UPSCALE=fsr1 (#1273) enhances the window; src/rt/gui.c stamps the run with
        # an ACE_MODE line and a phase=present_upscale boot event, so a clean boot still fails.
        clean_tail = [event("first_frame", source="cpu", nonzero_pixels=9)]
        stamp = "ACE_MODE: present upscale fsr1 (the window and its recording; captures hold the guest's frame)\n"
        result = self.parse([stamp] + self.ordered_prefix() + clean_tail)
        self.assertFalse(result["ok"])
        self.assertFalse(result["aceMode"])
        self.assertEqual(result["presentUpscale"], "fsr1")
        self.assertEqual(result["disqualifyingReasons"], ["present-upscale-run"])
        # SR_QUIET silences stderr; the boot event alone still says it.
        events_only = self.parse([event("present_upscale", mode="fsr1")] + self.ordered_prefix() + clean_tail)
        self.assertFalse(events_only["ok"])
        self.assertEqual(events_only["presentUpscale"], "fsr1")
        self.assertEqual(events_only["disqualifyingReasons"], ["present-upscale-run"])
        # An authentic run carries neither, and both stamps together name both reasons.
        authentic = self.parse(self.ordered_prefix() + clean_tail)
        self.assertTrue(authentic["ok"])
        self.assertIsNone(authentic["presentUpscale"])
        ace_stamp = "ACE_MODE: on (af=16, text=on, readout=off, notice=on, wide=off, smooth=off)\n"
        both = self.parse([ace_stamp, stamp] + self.ordered_prefix() + clean_tail)
        self.assertEqual(both["disqualifyingReasons"], ["ace-mode-run", "present-upscale-run"])

    def test_runtime_fault_is_disqualifying(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + ["ERROR: dispatch failure\n", event("first_frame", source="cpu", nonzero_pixels=1)]
        )
        self.assertFalse(result["ok"])
        self.assertEqual(result["faultCount"], 1)
        self.assertIn("disqualifying-fault", result["disqualifyingReasons"])

    def test_stalled_phase_is_disqualifying(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [event("stalled"), event("first_frame", source="cpu", nonzero_pixels=1)]
        )
        self.assertFalse(result["ok"])
        self.assertTrue(result["stalled"])
        self.assertIn("stalled", result["disqualifyingReasons"])

    def test_no_new_flip_observation_is_reported_not_disqualifying(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [
                event("stalled", observation="no_new_flip", no_frame_vblanks="600", seconds="10"),
                event("first_frame", source="cpu", nonzero_pixels=1),
            ]
        )
        self.assertTrue(result["ok"])
        self.assertTrue(result["stalled"])
        self.assertNotIn("stalled", result["disqualifyingReasons"])
        self.assertIn("no-frame-observation", result["observations"])

    def test_dark_picture_observation_is_reported_not_disqualifying(self) -> None:
        # src/rt/hle_display.c reports a long dark stretch (a fade) as a neutral observation.
        result = self.parse(
            self.ordered_prefix()
            + [
                event("first_frame", source="cpu", nonzero_pixels=1),
                event("stalled", observation="dark_picture", dark_vblanks="600", seconds="10"),
            ]
        )
        self.assertTrue(result["ok"], result["disqualifyingReasons"])
        self.assertEqual(result["observations"], ["dark-picture-observation"])

    def test_a_neutral_observation_does_not_hide_a_bare_stall(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [
                event("stalled", observation="no_new_flip", no_frame_vblanks="600", seconds="10"),
                event("stalled"),
                event("first_frame", source="cpu", nonzero_pixels=1),
            ]
        )
        self.assertFalse(result["ok"])
        self.assertIn("stalled", result["disqualifyingReasons"])
        self.assertIn("no-frame-observation", result["observations"])

    def test_a_bare_stall_survives_a_later_neutral_observation(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [
                event("stalled"),
                event("stalled", observation="no_new_flip", no_frame_vblanks="600", seconds="10"),
                event("first_frame", source="cpu", nonzero_pixels=1),
            ]
        )
        self.assertFalse(result["ok"])
        self.assertIn("stalled", result["disqualifyingReasons"])
        self.assertIn("no-frame-observation", result["observations"])

    def test_an_unknown_stall_observation_is_disqualifying(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=1), event("stalled", observation="new_kind")]
        )
        self.assertFalse(result["ok"])
        self.assertIn("stalled", result["disqualifyingReasons"])

    def test_a_run_that_stopped_at_a_named_boundary_after_its_first_frame_fails(self) -> None:
        # The runtime's unsupported-import stop (src/rt/hle.c): the stderr lines, then the
        # boot event, then the run exits. A content-validated first frame does not make it fault-free.
        result = self.parse(
            self.ordered_prefix()
            + [
                event("first_frame", source="cpu", nonzero_pixels=1),
                event("stop", reason="semantic-boundary", boundary="unsupported-import-sceFoo", issue=308),
            ]
        )
        self.assertFalse(result["ok"])
        self.assertIn("semantic-stop", result["disqualifyingReasons"])
        self.assertEqual(result["stops"], ["semantic-boundary:unsupported-import-sceFoo at line 7"])
        for line in ("HLE: unimplemented nid 0x12345678 (unknown) (thread uid 0x1)\n",
                     "UNSUPPORTED_IMPORT: sceFoo 0x12345678; the run stops here (#308)\n"):
            with self.subTest(line=line):
                result = self.parse(
                    self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=1), line]
                )
                self.assertFalse(result["ok"])
                self.assertIn("disqualifying-fault", result["disqualifyingReasons"])

    def test_a_semantic_boundary_note_alone_is_not_a_stop(self) -> None:
        # The runtime prints SEMANTIC_BOUNDARY for a modeled PSP error it returns to the guest.
        result = self.parse(
            self.ordered_prefix()
            + [
                "SEMANTIC_BOUNDARY: IO_LSEEK_OUT_OF_RANGE: sceIoLseek to a destination beyond the "
                "descriptor's 32-bit position is not supported yet (0x80010086)\n",
                event("first_frame", source="cpu", nonzero_pixels=1),
            ]
        )
        self.assertTrue(result["ok"], result["disqualifyingReasons"])

    def test_gpu_present_only_is_liveness_not_visual_success(self) -> None:
        lines = self.ordered_prefix() + [event("first_frame", source="gpu")]
        strict = self.parse(lines)
        self.assertFalse(strict["ok"])
        self.assertEqual(strict["frameEvidence"], "present-submitted")
        self.assertEqual(strict["requiredFrameEvidence"], "content-validated")

        liveness = self.parse(lines, allow_present_only=True)
        self.assertTrue(liveness["ok"])
        self.assertEqual(liveness["frameEvidence"], "present-submitted")
        self.assertEqual(liveness["requiredFrameEvidence"], "present-submitted")

    def test_invalid_nonzero_count_fails_without_crashing(self) -> None:
        result = self.parse(self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels="bogus")])
        self.assertFalse(result["ok"])
        self.assertEqual(result["nonzeroPixels"], 0)
        self.assertEqual(result["faultCount"], 1)
        self.assertIn("invalid nonzero_pixels", result["faults"][0])

    def test_malformed_host_path_is_disqualifying(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + ["Open(host0:)\n", event("first_frame", source="cpu", nonzero_pixels=1)]
        )
        self.assertFalse(result["ok"])
        self.assertEqual(result["malformedHostPaths"], 1)
        self.assertIn("malformed-host-path", result["disqualifyingReasons"])

    def test_black_first_frame_with_later_content_passes(self) -> None:
        for source in ("cpu", "gpu"):
            fields = {"source": source, "nonzero_pixels": 0} if source == "cpu" else {"source": source}
            result = self.parse(
                self.ordered_prefix()
                + [event("first_frame", **fields), event("first_content", vblank=600, brightest=77)]
            )
            self.assertTrue(result["ok"], (source, result["disqualifyingReasons"]))
            self.assertEqual(result["frameEvidence"], "content-validated")
            self.assertEqual(result["frameContentSource"], "first_content")
            self.assertEqual(result["firstContentVblank"], 600)
            self.assertEqual(result["firstContentBrightest"], 77)

    def test_first_frame_content_wins_and_names_its_source(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=4), event("first_content", vblank=300, brightest=9)]
        )
        self.assertTrue(result["ok"])
        self.assertEqual(result["frameContentSource"], "first_frame")

    def test_all_black_run_still_fails_by_name(self) -> None:
        for fields in ({"source": "cpu", "nonzero_pixels": 0}, {"source": "gpu"}):
            result = self.parse(self.ordered_prefix() + [event("first_frame", **fields)])
            self.assertFalse(result["ok"])
            self.assertEqual(result["disqualifyingReasons"], ["frame-content-unvalidated"])
            self.assertIsNone(result["frameContentSource"])
            self.assertIsNone(result["firstContentVblank"])

    def test_first_content_at_or_below_the_dark_threshold_is_a_named_fault(self) -> None:
        # The runtime emits first_content only above SR_PICTURE_DARK_MAX, so these cannot come from a
        # correct runtime: a fault, and never content.
        for brightest in (0, 1, 8):
            result = self.parse(
                self.ordered_prefix()
                + [event("first_frame", source="cpu", nonzero_pixels=0),
                   event("first_content", vblank=300, brightest=brightest)]
            )
            self.assertFalse(result["ok"], brightest)
            self.assertEqual(result["faultCount"], 1, brightest)
            self.assertIn("not above the dark threshold", result["faults"][0])
            self.assertEqual(
                result["disqualifyingReasons"], ["disqualifying-fault", "frame-content-unvalidated"]
            )
            self.assertIsNone(result["frameContentSource"])

    def test_first_content_just_above_the_dark_threshold_is_content(self) -> None:
        result = self.parse(
            self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=0), event("first_content", vblank=300, brightest=9)]
        )
        self.assertTrue(result["ok"], result["disqualifyingReasons"])
        self.assertEqual(result["frameContentSource"], "first_content")
        self.assertEqual(result["faultCount"], 0)

    def test_dark_threshold_matches_the_runtime_constant(self) -> None:
        header = (ROOT / "src" / "rt" / "fbcap.h").read_text(encoding="utf-8")
        match = re.search(r"#define\s+SR_PICTURE_DARK_MAX\s+(\d+)", header)
        self.assertIsNotNone(match)
        assert match is not None
        self.assertEqual(boot_gate.PICTURE_DARK_MAX, int(match.group(1)))

    def test_first_content_without_first_frame_proves_nothing(self) -> None:
        result = self.parse(self.ordered_prefix() + [event("first_content", vblank=300, brightest=50)])
        self.assertFalse(result["ok"])
        self.assertIn("frame-content-unvalidated", result["disqualifyingReasons"])

    def test_invalid_first_content_brightest_is_a_fault(self) -> None:
        for fields in ({"vblank": 300, "brightest": "bogus"}, {"vblank": 300}):
            result = self.parse(
                self.ordered_prefix()
                + [event("first_frame", source="cpu", nonzero_pixels=0), event("first_content", **fields)]
            )
            self.assertFalse(result["ok"])
            self.assertEqual(result["faultCount"], 1)
            self.assertIn("invalid first_content brightest", result["faults"][0])

    def test_missing_frame_fails_with_stable_fields(self) -> None:
        result = self.parse(self.ordered_prefix())
        self.assertFalse(result["ok"])
        self.assertIsNone(result["frameSource"])
        self.assertEqual(result["frameEvidence"], "none")
        self.assertEqual(result["lastPhase"], "display_flip")

    def test_allow_present_only_requires_real_boolean_in_library_api(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "run.log"
            path.write_text("", encoding="utf-8")
            with self.assertRaisesRegex(TypeError, "must be a boolean"):
                boot_gate.parse_log(str(path), allow_present_only=1)  # type: ignore[arg-type]

    def test_main_exit_codes_and_json_contract(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            missing = root / "missing.log"
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(boot_gate.main([str(missing), "--json"]), 2)

            valid = root / "valid.log"
            valid.write_text(
                "".join(self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=1)]),
                encoding="utf-8",
            )
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                self.assertEqual(boot_gate.main([str(valid), "--json"]), 0)
            self.assertIn('"frameEvidence": "content-validated"', output.getvalue())

    def test_boot_event_requires_word_boundary(self) -> None:
        """Unrelated tokens ending in BOOT_EVENT must not forge boot milestones."""
        result = self.parse(
            self.ordered_prefix()
            + ["FAKE_BOOT_EVENT phase=first_frame source=cpu nonzero_pixels=1\n"]
        )
        self.assertFalse(result["ok"])
        self.assertEqual(result["frameEvidence"], "none")
        self.assertIn("milestones-incomplete-or-out-of-order", result["disqualifyingReasons"])

    def test_quoted_event_values_preserve_spaces_and_strip_quotes(self) -> None:
        """Callers reading events and stops expect quoted multi-word values unquoted and intact."""
        result = self.parse(
            self.ordered_prefix()
            + [
                event("first_frame", source="cpu", nonzero_pixels=1),
                'BOOT_EVENT phase=stop reason="semantic boundary" boundary="two words"\n',
            ]
        )
        self.assertFalse(result["ok"])
        self.assertEqual(result["stops"], ["semantic boundary:two words at line 7"])
        stop_event = next(e for e in result["events"] if e.get("phase") == "stop")
        self.assertEqual(stop_event["reason"], "semantic boundary")
        self.assertEqual(stop_event["boundary"], "two words")

    def test_ace_mode_and_present_upscale_banners_require_boundary_and_allow_prefix(self) -> None:
        """Prefixed ACE_MODE banners still disqualify, while attached non-boundary tokens do not."""
        clean_tail = self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]

        prefixed_ace = self.parse(["[00:01] ACE_MODE: on (af=16)\n"] + clean_tail)
        self.assertFalse(prefixed_ace["ok"])
        self.assertTrue(prefixed_ace["aceMode"])
        self.assertEqual(prefixed_ace["disqualifyingReasons"], ["ace-mode-run"])

        attached_ace = self.parse(["NOTACE_MODE: on (af=16)\n"] + clean_tail)
        self.assertTrue(attached_ace["ok"])
        self.assertFalse(attached_ace["aceMode"])

        prefixed_upscale = self.parse(["[00:01] ACE_MODE: present upscale fsr1\n"] + clean_tail)
        self.assertFalse(prefixed_upscale["ok"])
        self.assertEqual(prefixed_upscale["presentUpscale"], "fsr1")
        self.assertEqual(prefixed_upscale["disqualifyingReasons"], ["present-upscale-run"])

        attached_upscale = self.parse(["NOTACE_MODE: present upscale fsr1\n"] + clean_tail)
        self.assertTrue(attached_upscale["ok"])
        self.assertIsNone(attached_upscale["presentUpscale"])

    def test_first_frame_defaults_source_to_cpu_when_omitted(self) -> None:
        """An omitted first_frame source defaults to cpu so blank frames cannot pass as GPU present."""
        result = self.parse(
            self.ordered_prefix() + [event("first_frame", nonzero_pixels=0)],
            allow_present_only=True,
        )
        self.assertFalse(result["ok"])
        self.assertEqual(result["frameSource"], "cpu")
        self.assertEqual(result["frameEvidence"], "blank-or-unvalidated")

    def test_first_frame_and_first_content_use_their_earliest_events(self) -> None:
        """Evidence comes from the first first_frame and first_content events, not later duplicates."""
        dup_frame = self.parse(
            self.ordered_prefix()
            + [
                event("first_frame", source="cpu", nonzero_pixels=0),
                event("first_frame", source="cpu", nonzero_pixels=50),
            ]
        )
        self.assertFalse(dup_frame["ok"])
        self.assertEqual(dup_frame["nonzeroPixels"], 0)
        self.assertEqual(dup_frame["frameEvidence"], "blank-or-unvalidated")

        dup_content = self.parse(
            self.ordered_prefix()
            + [
                event("first_frame", source="cpu", nonzero_pixels=0),
                event("first_content", vblank=300, brightest=20),
                event("first_content", vblank=600, brightest=99),
            ]
        )
        self.assertTrue(dup_content["ok"])
        self.assertEqual(dup_content["firstContentVblank"], 300)
        self.assertEqual(dup_content["firstContentBrightest"], 20)

    def test_invalid_utf8_bytes_in_log_are_replaced_without_crashing(self) -> None:
        """Corrupt non-UTF-8 log bytes must decode with replacement and flag malformed host opens."""
        raw = (
            "".join(self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=1)]).encode("utf-8")
            + b"Open(host0:\xff)\n"
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            path = Path(temp_dir) / "raw.log"
            path.write_bytes(raw)
            result = boot_gate.parse_log(str(path))
        self.assertFalse(result["ok"])
        self.assertEqual(result["malformedHostPaths"], 1)
        self.assertIn("malformed-host-path", result["disqualifyingReasons"])

    def test_host_path_check_ignores_valid_opens_and_non_open_control_bytes(self) -> None:
        """Valid host0 opens and unrelated lines with control/replacement bytes must not disqualify."""
        result = self.parse(
            self.ordered_prefix()
            + [
                "Open(host0:data/menu.bin)\n",
                "unrelated noise \x03 and \ufffd here\n",
                event("first_frame", source="cpu", nonzero_pixels=1),
            ]
        )
        self.assertTrue(result["ok"])
        self.assertEqual(result["malformedHostPaths"], 0)

    def test_present_upscale_keeps_first_banner_and_handles_missing_event_mode(self) -> None:
        """The first present-upscale banner wins, and a bare present_upscale event still disqualifies."""
        clean_tail = self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=9)]

        multi = self.parse(
            [
                "ACE_MODE: present upscale fsr1\n",
                "ACE_MODE: present upscale bilinear\n",
                event("present_upscale", mode="event_mode"),
            ]
            + clean_tail
        )
        self.assertFalse(multi["ok"])
        self.assertEqual(multi["presentUpscale"], "fsr1")

        bare_event = self.parse([event("present_upscale")] + clean_tail)
        self.assertFalse(bare_event["ok"])
        self.assertEqual(bare_event["presentUpscale"], "unknown")
        self.assertEqual(bare_event["disqualifyingReasons"], ["present-upscale-run"])

    def test_missing_phase_and_empty_log_and_bare_stop_use_stable_fallbacks(self) -> None:
        """JSON consumers rely on stable fallback names for empty logs and incomplete events."""
        empty = self.parse([])
        self.assertFalse(empty["ok"])
        self.assertEqual(empty["lastPhase"], "not-started")

        no_phase = self.parse(["BOOT_EVENT detail=1\n"])
        self.assertFalse(no_phase["ok"])
        self.assertEqual(no_phase["lastPhase"], "unknown")

        bare_stop = self.parse(
            self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=1), event("stop")]
        )
        self.assertFalse(bare_stop["ok"])
        self.assertEqual(bare_stop["stops"], ["unknown:unknown at line 7"])

    def test_duplicate_neutral_stall_observations_are_deduplicated(self) -> None:
        """Repeated identical neutral stall observations are listed only once in observations."""
        result = self.parse(
            self.ordered_prefix()
            + [
                event("stalled", observation="no_new_flip", no_frame_vblanks="600", seconds="10"),
                event("stalled", observation="no_new_flip", no_frame_vblanks="1200", seconds="20"),
                event("first_frame", source="cpu", nonzero_pixels=1),
            ]
        )
        self.assertTrue(result["ok"])
        self.assertEqual(result["observations"], ["no-frame-observation"])

    def test_absent_first_content_reports_none_brightest_and_faults_keep_last_twenty(self) -> None:
        """firstContentBrightest is None without first_content, and faults retains the last 20 entries."""
        clean = self.parse(self.ordered_prefix() + [event("first_frame", source="cpu", nonzero_pixels=1)])
        self.assertTrue(clean["ok"])
        self.assertIsNone(clean["firstContentBrightest"])

        many_faults = self.parse(
            self.ordered_prefix()
            + [event("first_frame", source="cpu", nonzero_pixels=1)]
            + [f"ERROR: fault {i}\n" for i in range(1, 26)]
        )
        self.assertFalse(many_faults["ok"])
        self.assertEqual(many_faults["faultCount"], 25)
        self.assertEqual(len(many_faults["faults"]), 20)
        self.assertEqual(many_faults["faults"][0], "ERROR: fault 6")
        self.assertEqual(many_faults["faults"][-1], "ERROR: fault 25")

    def test_main_cli_handles_failure_exit_allow_present_only_and_text_output(self) -> None:
        """CLI callers depend on exit code 1 on failure, --allow-present-only, and text/JSON output."""
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            missing = root / "missing.log"

            missing_json_out = io.StringIO()
            with contextlib.redirect_stdout(missing_json_out):
                self.assertEqual(boot_gate.main([str(missing), "--json"]), 2)
            payload = json.loads(missing_json_out.getvalue())
            self.assertFalse(payload["ok"])
            self.assertEqual(payload["error"], "log-not-found")

            missing_text_out = io.StringIO()
            with contextlib.redirect_stdout(missing_text_out):
                self.assertEqual(boot_gate.main([str(missing)]), 2)
            self.assertIn("BOOT GATE: log not found:", missing_text_out.getvalue())

            gpu_log = root / "gpu.log"
            gpu_log.write_text(
                "".join(self.ordered_prefix() + [event("first_frame", source="gpu")]),
                encoding="utf-8",
            )

            fail_out = io.StringIO()
            with contextlib.redirect_stdout(fail_out):
                self.assertEqual(boot_gate.main([str(gpu_log)]), 1)
            fail_text = fail_out.getvalue()
            self.assertIn("BOOT GATE: FAIL", fail_text)
            self.assertIn("[x] first_frame", fail_text)
            self.assertIn("[!] frame-content-unvalidated", fail_text)

            pass_out = io.StringIO()
            with contextlib.redirect_stdout(pass_out):
                self.assertEqual(boot_gate.main([str(gpu_log), "--allow-present-only"]), 0)
            self.assertIn("BOOT GATE: PASS", pass_out.getvalue())


if __name__ == "__main__":
    unittest.main()
