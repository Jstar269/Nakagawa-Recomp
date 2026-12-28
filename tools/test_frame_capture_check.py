#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
#
# Unit tests for tools/frame_capture_check.py: frame numbering, black/stale detection,
# capture-result accounting, present-gap classification. Synthetic frames only.

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import frame_capture_check as fcc  # noqa: E402
import hle_sources  # noqa: E402


def write_ppm(path, w, h, fill):
    """P6 PPM where every pixel's R,G,B are the byte `fill`."""
    body = bytes([fill]) * (w * h * 3)
    Path(path).write_bytes(b"P6\n%d %d\n255\n" % (w, h) + body)


class XmbMenuTest(unittest.TestCase):
    """Synthetic route and present records from src/rt/hle_route.c and hle_display.c (#5328)."""

    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.profile = self.root / "menus.json"
        for name, red in (("home", 10), ("parent", 40), ("page", 100), ("neighbor", 116)):
            self.picture(self.root / name, red)
        self.models = {}
        for model, button, cancel in (("A", "CROSS", "CIRCLE"), ("B", "CIRCLE", "CROSS")):
            self.models[model] = {
                "path": [{"signature": "0a" * 288, "image": "home"},
                         {"press": "RIGHT", "signature": "28" * 288, "image": "parent"},
                         {"press": button, "signature": "64" * 288, "image": "page"}],
                "cancel": cancel, "neighbors": ["neighbor"], "limit": 90, "within": 16, "threshold": 10,
            }
        self.models["B"]["path"][1]["signature"] = "36" * 288

    @staticmethod
    def picture(path, red):
        # The same highlight on every screen. Only the next pixel identifies the page.
        path.write_bytes(b"P6\n2 1\n255\n" + bytes([255, 255, 255, red, 50, 50]))

    def check_menu(self, model="A", page=100, back=40, ready=50, second=None, replace=None):
        import xmb_menu_check as menu

        def runtime(command, *, env, cwd, **kwargs):
            self.assertEqual(command, ["local-runtime"])
            self.assertEqual(env["SR_FBSNAP_WINDOWS"], "1-90")
            lines = Path(env["SR_PADSCRIPT"]).read_text().splitlines()
            button, cancel = ("CROSS", "CIRCLE") if model == "A" else ("CIRCLE", "CROSS")
            signature = "28" if model == "A" else "36"
            self.assertIn("CHECKPOINT X1 tol=0 " + signature * 288, lines)
            self.assertEqual(lines[-16:], [
                "WAIT X0 90", "DELAY 8", "EXPECT X0", "PRESS RIGHT 1",
                "WAIT X1 16", "DELAY 8", "EXPECT X1", f"PRESS {button} 1",
                "WAIT X2 16", "DELAY 8", "EXPECT X2", f"PRESS {cancel} 1",
                "WAIT X1 16", "DELAY 8", "EXPECT X1", "END",
            ])
            folder = cwd / "build" / "snapshots"
            folder.mkdir(parents=True)
            log = []
            for step, name, start, red in ((0, "X0", 10, 10), (4, "X1", 30, 40),
                                           (8, "X2", 50, page), (12, "X1", 70, back)):
                at = ready if step == 8 else start
                log.append(f"ROUTE: reached {name} at vblank {at} (step {step}, d=0)")
                for v in (start, start + 2, start + 4):
                    # The present at the marker need not show the new page.
                    color = 40 if v == start else red
                    if v == 54 and second is not None:
                        color = second
                    file = f"frame_v{v}.ppm"
                    self.picture(folder / file, color)
                    log.append(f"FBSNAP f={v} swapchain capture -> {file} (result=1)")
                log.append(f"ROUTE: confirmed {name} at vblank {start + 9} (step {step + 2}, d=0)")
            log.append("ROUTE_OK: 16 steps completed by vblank 79")
            stderr = "\n".join(log)
            if replace:
                stderr = stderr.replace(*replace)
            return subprocess.CompletedProcess(command, 0, b"", stderr.encode())

        self.profile.write_text(json.dumps(self.models), encoding="utf-8")
        out = io.StringIO()
        with mock.patch.object(subprocess, "run", runtime), contextlib.redirect_stdout(out):
            code = menu.main([str(self.profile), model, "local-runtime"])
        return code, out.getvalue().strip()

    def test_model_route_and_return(self):
        for model in self.models:
            self.assertEqual(self.check_menu(model), (0, "PASS"))
        self.assertEqual(self.check_menu("unknown"), (3, "Inconclusive unknown model"))

    def test_wrong_page_and_failed_cancel(self):
        self.assertEqual(self.check_menu(page=116), (1, "FAIL step 2 wrong screen"))
        self.assertEqual(self.check_menu(back=100), (1, "FAIL cancel wrong screen"))

    def test_ambiguous_and_unrecognized(self):
        for red in (108, 200):
            self.assertEqual(self.check_menu(page=red), (3, "Inconclusive step 2 ambiguous screen"))

    def test_late_or_unfinished_transition(self):
        self.assertEqual(self.check_menu(ready=56), (3, "Inconclusive late transition"))
        for ready in (53, 54):  # one present after the marker, and none
            self.assertEqual(self.check_menu(ready=ready), (3, "Inconclusive step 2 missing presents"))
        self.assertEqual(self.check_menu(second=40), (1, "FAIL step 2 wrong screen"))

    def test_route_and_capture_evidence_required(self):
        for change, reason in (
            (("ROUTE_OK:", "unfinished"), "incomplete route"),
            (("reached X2", "reached X1"), "invalid readiness marker"),
            (("frame_v54.ppm (result=1)", "frame_v54.ppm (result=-1)"), "invalid capture"),
        ):
            with self.subTest(change=change):
                self.assertEqual(self.check_menu(replace=change), (3, "Inconclusive " + reason))


class FrameNumberTest(unittest.TestCase):
    def test_rotating_names(self):
        self.assertEqual(fcc.frame_number("frame_0012.ppm"), ("n", 12))
        self.assertEqual(fcc.frame_number("frame_0000.ppm"), ("n", 0))
        self.assertEqual(fcc.frame_number("frame_12345.ppm"), ("n", 12345))

    def test_windows_names(self):
        self.assertEqual(fcc.frame_number("frame_v8300.ppm"), ("v", 8300))

    def test_non_capture_names_ignored(self):
        self.assertIsNone(fcc.frame_number("snap_1.ppm"))
        self.assertIsNone(fcc.frame_number("present_source.ppm"))
        self.assertIsNone(fcc.frame_number("stderr.log"))


class PpmParseTest(unittest.TestCase):
    def test_parse_roundtrip(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frame_0001.ppm"
            write_ppm(p, 4, 3, 128)
            w, h, body = fcc.parse_ppm(p)
            self.assertEqual((w, h), (4, 3))
            self.assertEqual(len(body), 4 * 3 * 3)
            self.assertEqual(body, b"\x80" * (4 * 3 * 3))

    def test_malformed_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frame_0001.ppm"
            p.write_bytes(b"not a ppm")
            self.assertIsNone(fcc.parse_ppm(p))

    def test_size_limit_exact_accepted_over_refused_and_read_bounded(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frame_0001.ppm"
            write_ppm(p, 4, 3, 128)
            exact = len(p.read_bytes())

            requested = []
            real_open = Path.open

            class RecordingHandle:
                def __init__(self, inner):
                    self._inner = inner

                def read(self, size=-1):
                    requested.append(size)
                    return self._inner.read(size)

                def __enter__(self):
                    return self

                def __exit__(self, *exc):
                    return self._inner.__exit__(*exc)

            def wrapped_open(path_self, mode="r", *args, **kwargs):
                handle = real_open(path_self, mode, *args, **kwargs)
                if path_self.resolve() == p.resolve() and "b" in mode:
                    return RecordingHandle(handle)
                return handle

            with mock.patch.object(fcc, "MAX_PPM_BYTES", exact), \
                    mock.patch.object(Path, "open", wrapped_open):
                parsed = fcc.parse_ppm(p)
            self.assertIsNotNone(parsed)
            self.assertEqual((parsed[0], parsed[1]), (4, 3))
            self.assertEqual(requested, [exact + 1])

            requested.clear()
            with mock.patch.object(fcc, "MAX_PPM_BYTES", exact - 1), \
                    mock.patch.object(Path, "open", wrapped_open):
                with self.assertRaisesRegex(fcc.FrameCaptureError, "exceeds the .* capture limit"):
                    fcc.parse_ppm(p)
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    rc = fcc.main(["--dir", d])
            self.assertEqual(rc, 1)
            self.assertIn("verdict=hard-error", out.getvalue())
            self.assertEqual(requested, [exact, exact])


class BlackAndStaleTest(unittest.TestCase):
    def test_black_and_distinct_frames(self):
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0000.ppm", 8, 8, 0)      # black
            write_ppm(Path(d) / "frame_0002.ppm", 8, 8, 200)    # bright
            frames = fcc.analyze_frames(d)
            self.assertEqual(len(frames), 2)
            self.assertTrue(frames[0]["black"])
            self.assertFalse(frames[1]["black"])

    def test_stale_duplicate_detected(self):
        """Identical consecutive frames must be reported as duplicate_consecutive.

        This asserts through run_check, which is where the stale-frame signal is
        produced. Asserting only that two files hash equal would leave
        duplicate_consecutive uncovered, so deleting that logic would keep the
        suite green.
        """
        import json

        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0000.ppm", 8, 8, 77)
            write_ppm(Path(d) / "frame_0002.ppm", 8, 8, 77)     # identical content
            out = Path(d) / "report.json"
            fcc.run_check(d, None, str(out))
            report = json.loads(out.read_text())
            pairs = [
                (p["first"], p["second"])
                for p in report["duplicate_consecutive"]
            ]
            self.assertIn(("frame_0000.ppm", "frame_0002.ppm"), pairs)

    def test_distinct_frames_are_not_duplicates(self):
        """The mirror image: genuinely different frames must NOT be flagged."""
        import json

        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0000.ppm", 8, 8, 77)
            write_ppm(Path(d) / "frame_0002.ppm", 8, 8, 200)   # different content
            out = Path(d) / "report.json"
            fcc.run_check(d, None, str(out))
            report = json.loads(out.read_text())
            self.assertEqual(report["duplicate_consecutive"], [])

    def test_duplicates_are_not_compared_across_capture_sequences(self):
        """frame_<n> and frame_v<n> are different sequences; never compare across.

        analyze_frames() sorts by (style, frame), so identical content in a
        rotating frame and a window frame would otherwise be reported as a
        duplicate pair even though they were never adjacent in one run.
        """
        import json

        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0000.ppm", 8, 8, 55)     # rotating
            write_ppm(Path(d) / "frame_v8300.ppm", 8, 8, 55)    # window, same bytes
            out = Path(d) / "report.json"
            fcc.run_check(d, None, str(out))
            report = json.loads(out.read_text())
            self.assertEqual(report["duplicate_consecutive"], [])


class LogClassificationTest(unittest.TestCase):
    LOG = """\
FBSNAP f=100 swapchain capture -> build/snapshots/frame_0100.ppm (result=1)
FBSNAP f=101 swapchain capture -> SKIPPED (no present serviced this frame)
FBSNAP f=102 swapchain capture -> build/snapshots/frame_0102.ppm (result=-1)
PRESENT_GAP: vcount=5000 last_host_present=4700 gap=300 (~5s) -- guest running, no host present serviced
WATCHDOG: no frame presented for 900 vblanks (~15s)
FBSNAP f=200 -> snap_1.ppm
"""

    def test_classify(self):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "stderr.log"
            log.write_text(self.LOG, encoding="utf-8")
            r = fcc.classify_log(str(log))
            self.assertEqual([c["result"] for c in r["capture_results"]], [1, -1])
            self.assertEqual(r["skipped"], [101])
            self.assertEqual(r["present_gaps"][0]["gap"], 300)
            self.assertEqual(r["watchdogs"], [{"vblanks": 900}])
            self.assertEqual(len(r["legacy"]), 1)

    def test_missing_log_is_an_error_not_an_empty_report(self):
        """A --log path that does not exist must fail loudly.

        Silently treating it as an empty log reports "no capture lines seen" for
        a mistyped path, which is indistinguishable from a clean run.
        """
        with tempfile.TemporaryDirectory() as d:
            missing = Path(d) / "typo.log"
            with self.assertRaises(FileNotFoundError):
                fcc.classify_log(str(missing))

    def test_absent_log_argument_is_not_an_error(self):
        """No --log at all is legitimate: the tool then only sees the frames."""
        report = fcc.classify_log(None)
        self.assertEqual(report["capture_results"], [])
        self.assertEqual(report["watchdogs"], [])

    def test_gap_classification(self):
        self.assertEqual(
            fcc.present_gap_classification(
                {"present_gaps": [{"gap": 300}], "watchdogs": []}
            ),
            "guest-running-no-present",
        )
        self.assertEqual(
            fcc.present_gap_classification(
                {"present_gaps": [], "watchdogs": [{"vblanks": 900}]}
            ),
            "guest-stalled-no-flip",
        )
        self.assertEqual(
            fcc.present_gap_classification({"present_gaps": [], "watchdogs": []}),
            "no-gap-recorded",
        )


class EmittedFormatContractTest(unittest.TestCase):
    """The parsers must match the strings the runtime ACTUALLY prints.

    This tool was recovered from an unlanded branch and reinstated after its
    watchdog pattern silently stopped matching: the runtime says "no new frame
    presented", the old pattern said "no frame presented", and nothing failed --
    the watchdog class was simply never populated again.

    The samples below are rendered from the format strings in src/rt/hle_display.c,
    and test_live_emitter_strings_in_hle_c requires each format string in the HLE
    sources, so a wording change upstream fails here instead of degrading silently.
    """

    # Rendered from src/rt/hle_display.c ("FBSNAP f=%u swapchain capture -> %s (result=%d)").
    LIVE_RESULT_LINES = (
        "FBSNAP f=120 swapchain capture -> build/snapshots/frame_0120.ppm (result=1)\n",
        "FBSNAP f=121 swapchain capture -> build/snapshots/frame_0121.ppm (result=-1)\n",
    )
    # Verbatim from src/rt/hle_display.c (the swapchain capture's SKIPPED line).
    LIVE_SKIPPED_LINE = (
        "FBSNAP f=122 swapchain capture -> SKIPPED (no present serviced this frame)\n"
    )
    # The two adjacent C literals of the watchdog line in src/rt/hle_display.c, which
    # prints it with the stalled vblank count and that count / 60 (whole seconds).
    WATCHDOG_FORMAT = "WATCHDOG: no new frame presented for %u vblanks (~%us) - neutral "
    WATCHDOG_FORMAT_TAIL = "NO-NEW-FLIP observation, not by itself a hang/stall verdict"
    LIVE_WATCHDOG_LINE = (
        WATCHDOG_FORMAT.replace("%u", "%d") % (900, 900 // 60) + WATCHDOG_FORMAT_TAIL + "\n"
    )

    def test_result_lines_match_live_format(self):
        for line in self.LIVE_RESULT_LINES:
            m = fcc.RE_RESULT.search(line)
            self.assertIsNotNone(m, f"RE_RESULT stopped matching: {line!r}")
            self.assertIsInstance(int(m.group(1)), int)
            self.assertIsInstance(int(m.group(3)), int)

    def test_skipped_line_matches_live_format(self):
        self.assertIsNotNone(
            fcc.RE_SKIPPED.search(self.LIVE_SKIPPED_LINE),
            "RE_SKIPPED stopped matching the emitted SKIPPED line",
        )

    def test_legacy_sync_failure_is_not_a_dropped_present(self):
        """src/rt/hle_display.c emits "FBSNAP f=%u -> SKIPPED (synchronisation failed)".

        Only the legacy VRAM-side dump failed: the swapchain line for the same frame
        follows it and says whether the present was captured or dropped. It is
        neither a legacy capture of a file named "SKIPPED" nor a dropped present.
        """
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0300.ppm", 8, 8, 90)
            log = Path(d) / "stderr.log"
            log.write_text(
                "FBSNAP f=300 -> SKIPPED (synchronisation failed)\n"
                "FBSNAP f=300 swapchain capture -> build/snapshots/frame_0300.ppm (result=1)\n"
                "FBSNAP f=301 -> SKIPPED (synchronisation failed)\n"
                "FBSNAP f=301 swapchain capture -> SKIPPED (no present serviced this frame)\n",
                encoding="utf-8",
            )
            r = fcc.classify_log(str(log))
            self.assertEqual(r["skipped"], [301])
            self.assertEqual(r["legacy_sync_failures"], [300, 301])
            self.assertEqual(r["legacy"], [])
            res = fcc.run_check(d, str(log), None)
            self.assertEqual(res["skipped_presents"], 1)
            self.assertEqual(res["legacy_sync_failures"], 2)

    def test_live_emitter_strings_in_hle_c(self):
        """The hand-copied samples must still agree with the actual emitter.

        A commit that rewords hle.c and updates these constants together would
        otherwise leave the patterns stale with every test green -- the exact
        regression this class exists to prevent. Read the source and rebuild each
        sample from the format string the runtime actually uses.
        """
        src = hle_sources.text()
        checks = [
            (
                "FBSNAP f=%u swapchain capture -> %s (result=%d)",
                self.LIVE_RESULT_LINES[0],
                fcc.RE_RESULT,
            ),
            (
                "FBSNAP f=%u swapchain capture -> SKIPPED (no present serviced this frame)",
                self.LIVE_SKIPPED_LINE,
                fcc.RE_SKIPPED,
            ),
            (
                "FBSNAP f=%u -> SKIPPED (synchronisation failed)",
                None,
                fcc.RE_LEGACY_SKIPPED,
            ),
            # The watchdog line is rendered from these two literals above.
            (self.WATCHDOG_FORMAT, self.LIVE_WATCHDOG_LINE, fcc.RE_WATCHDOG),
            (self.WATCHDOG_FORMAT_TAIL, self.LIVE_WATCHDOG_LINE, fcc.RE_WATCHDOG),
        ]
        for fmt, sample, pattern in checks:
            self.assertIn(
                fmt, src,
                f"the HLE sources no longer contain the format string {fmt!r}; update the "
                f"sample and the pattern together",
            )
            if sample is not None:
                self.assertIsNotNone(
                    pattern.search(sample),
                    f"{pattern.pattern!r} does not match a line rendered from "
                    f"the live format string {fmt!r}",
                )
            else:
                # Render the format string the way the runtime does and require
                # the pattern to classify it as a dropped present.
                self.assertIsNotNone(
                    pattern.search(fmt.replace("%u", "300", 1)),
                    f"{pattern.pattern!r} does not match the line rendered from "
                    f"the live format string {fmt!r}",
                )

    def test_watchdog_line_matches_live_wording(self):
        """Regression: the runtime's wording is 'no NEW frame presented'."""
        m = fcc.RE_WATCHDOG.search(self.LIVE_WATCHDOG_LINE)
        self.assertIsNotNone(
            m,
            "RE_WATCHDOG no longer matches the emitted watchdog line; the "
            "'guest-stalled-no-flip' class would silently never be reported",
        )
        self.assertEqual(m.group(1), "900")

    def test_watchdog_still_accepts_legacy_wording(self):
        """Archived logs use the older 'no frame presented' phrasing."""
        m = fcc.RE_WATCHDOG.search("WATCHDOG: no frame presented for 42 vblanks\n")
        self.assertIsNotNone(m, "legacy watchdog wording must still parse")
        self.assertEqual(m.group(1), "42")

    def test_watchdog_survives_a_full_log_pass(self):
        """End-to-end: a live-format watchdog line must reach the report."""
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0001.ppm", 8, 8, 90)
            log = Path(d) / "stderr.log"
            log.write_text(
                "FBSNAP f=1 swapchain capture -> build/snapshots/frame_0001.ppm (result=1)\n"
                + self.LIVE_WATCHDOG_LINE,
                encoding="utf-8",
            )
            out = Path(d) / "capture_check.json"
            res = fcc.run_check(d, str(log), str(out))
            self.assertEqual(
                res["watchdog_events"], 1,
                "run_check must count the live-format watchdog line",
            )
            self.assertEqual(
                res["present_gap_classification"], "guest-stalled-no-flip",
            )


class RunCheckTest(unittest.TestCase):
    def test_missing_file_for_reported_success_is_hard_error(self):
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0001.ppm", 8, 8, 90)
            log = Path(d) / "stderr.log"
            log.write_text(
                "FBSNAP f=1 swapchain capture -> build/snapshots/frame_0001.ppm (result=1)\n"
                "FBSNAP f=2 swapchain capture -> build/snapshots/frame_0002.ppm (result=1)\n",
                encoding="utf-8",
            )
            out = Path(d) / "capture_check.json"
            res = fcc.run_check(d, str(log), str(out))
            self.assertEqual(res["verdict"], "hard-error")
            self.assertEqual(len(res["missing_for_success"]), 1)
            self.assertTrue(out.exists())
            # The manifest records a content hash per frame, never pixel bytes.
            self.assertIn("sha256", res["frames"][0])
            self.assertEqual(len(res["frames"][0]["sha256"]), 64)

    def test_capture_failure_is_warn_not_hard_error(self):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "stderr.log"
            log.write_text(
                "FBSNAP f=5 swapchain capture -> build/snapshots/frame_0005.ppm (result=-1)\n",
                encoding="utf-8",
            )
            res = fcc.run_check(d, str(log), None)
            self.assertEqual(res["verdict"], "warn")
            self.assertEqual(len(res["capture_failures"]), 1)

    def test_clean_sequence(self):
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_0000.ppm", 8, 8, 10)
            write_ppm(Path(d) / "frame_0002.ppm", 8, 8, 20)
            write_ppm(Path(d) / "frame_0004.ppm", 8, 8, 30)
            res = fcc.run_check(d, None, None)
            self.assertEqual(res["verdict"], "clean")
            self.assertEqual(res["total_frames"], 3)
            # A step of 2 is a normal 30 Hz present pattern: reported, not a warning.
            self.assertEqual(len(res["frame_number_gaps"]), 2)

    def test_empty_directory_without_a_log_is_not_clean(self):
        """No frame and no capture line proves nothing was presented: not a pass."""
        with tempfile.TemporaryDirectory() as d:
            res = fcc.run_check(d, None, None)
            self.assertEqual(res["total_frames"], 0)
            self.assertEqual(res["verdict"], "no-capture")
            self.assertEqual(fcc.main(["--dir", d]), fcc.EXIT_NO_CAPTURE)
            self.assertNotIn(fcc.EXIT_NO_CAPTURE, (0, 1, 2))

    def test_only_dropped_presents_is_not_clean(self):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "stderr.log"
            log.write_text(
                "FBSNAP f=7 swapchain capture -> SKIPPED (no present serviced this frame)\n",
                encoding="utf-8",
            )
            self.assertEqual(fcc.run_check(d, str(log), None)["verdict"], "no-capture")

    def test_fbdump_capture_is_accounted_by_its_own_name(self):
        """SR_FBDUMP publishes present_source.ppm (src/rt/fbcap_policy.c), not frame_*.ppm."""
        line = "FBSNAP f=40 swapchain capture -> present_source.ppm (result=1)\n"
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "present_source.ppm", 8, 8, 90)
            log = Path(d) / "stderr.log"
            log.write_text(line, encoding="utf-8")
            res = fcc.run_check(d, str(log), None)
            self.assertEqual(res["missing_for_success"], [])
            self.assertEqual(res["non_sequence_captures"], ["present_source.ppm"])
            self.assertEqual(res["verdict"], "clean")
            self.assertEqual(fcc.main(["--dir", d, "--log", str(log)]), 0)
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "stderr.log"
            log.write_text(line, encoding="utf-8")
            res = fcc.run_check(d, str(log), None)
            self.assertEqual(len(res["missing_for_success"]), 1)
            self.assertEqual(res["verdict"], "hard-error")

    def test_windows_named_frames(self):
        with tempfile.TemporaryDirectory() as d:
            write_ppm(Path(d) / "frame_v8300.ppm", 8, 8, 10)
            write_ppm(Path(d) / "frame_v8302.ppm", 8, 8, 20)
            res = fcc.run_check(d, None, None)
            self.assertEqual(res["total_frames"], 2)
            self.assertEqual(res["frames"][0]["frame"], 8300)

    def test_classify_log_streams_without_whole_file_read(self) -> None:
        from typing import TextIO, cast
        from unittest import mock

        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "stderr.log"
            log.write_text(
                ("x" * 5000) + "\nFBSNAP f=40 swapchain capture -> frame_0040.ppm (result=1)\n",
                encoding="utf-8",
            )
            read_called = False
            iterated = False
            real_open = Path.open

            class RecordingHandle:
                def __init__(self, inner: TextIO) -> None:
                    self._inner: TextIO = inner

                def read(self, size: int = -1) -> str:
                    nonlocal read_called
                    read_called = True
                    return self._inner.read(size)

                def __iter__(self):
                    nonlocal iterated
                    iterated = True
                    return iter(self._inner)

                def __enter__(self):
                    return self

                def __exit__(self, *exc):
                    return self._inner.__exit__(*exc)

            def wrapped_open(path_self: Path, mode: str = "r", *args, **kwargs):
                handle = real_open(path_self, mode, *args, **kwargs)
                if path_self.resolve() == log.resolve():
                    return RecordingHandle(cast(TextIO, handle))
                return handle

            with mock.patch.object(Path, "open", wrapped_open):
                res = fcc.classify_log(str(log))
            self.assertFalse(read_called)
            self.assertTrue(iterated)
            self.assertEqual(len(res["capture_results"]), 1)


if __name__ == "__main__":
    unittest.main()
