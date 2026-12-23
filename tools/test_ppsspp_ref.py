# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Offline tests for tools/ppsspp_ref.py (#1882).

No PPSSPP, no disc and no network: a fake debugger stands in for PPSSPP, the WebSocket client
talks to an in-process peer over a local socket pair, and every picture is synthetic.
"""

import base64
import contextlib
from fractions import Fraction
import hashlib
import io
import json
import math
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

import picture_gate  # noqa: E402
import pngcmp  # noqa: E402
import ppsspp_ref as pr  # noqa: E402

PERIOD = Fraction(1001 * 1000, 60)  # microseconds per PSP display period
W, H = 4, 2


def solid(rgb, w=W, h=H):
    return picture_gate.Frame(w, h, bytes(rgb) * (w * h))


def write_ppm(path, frame):
    Path(path).write_bytes(b"P6\n%d %d\n255\n" % (frame.width, frame.height) + frame.pixels)


def vblank_of(us):
    """The vblank whose display period contains emulated time ``us``."""
    return math.floor(Fraction(us) / PERIOD)


class FakePPSSPP:
    """A PPSSPP debugger model: emulated time moves only through cpu.runUntilTime.

    Its screenshot shows the current vblank number in pixel 0 (R low byte, G high byte) and
    whether cross is held in pixel 1, as BGRA with the rows flipped, so the driver's channel
    order and flip are exercised.
    """

    def __init__(self, pid=4242, version_has_pid=True, has_run_until=True, has_us=True,
                 stop_short_by=0, boot_us=0, overshoot_by=0):
        self.pid, self.version_has_pid = pid, version_has_pid
        self.has_run_until, self.has_us, self.stop_short_by = has_run_until, has_us, stop_short_by
        self.overshoot_by = overshoot_by
        self.us = boot_us
        self.stepping = False
        self.buttons = {}
        self.stick = None
        self.rtc = None
        self.outbox = []
        self.log = []  # (event, us, params)

    # the transport interface
    def send_text(self, text):
        msg = json.loads(text)
        event, ticket = msg.pop("event"), msg.pop("ticket", None)
        self.log.append((event, self.us, msg))
        handler = getattr(self, "on_" + event.replace(".", "_"), None)
        if handler is None:
            self.reply({"event": "error", "message": "Bad message: unknown event"}, ticket)
            return
        handler(msg, ticket)

    def recv_text(self, timeout):
        if not self.outbox:
            raise pr.CaptureFailed("fake: nothing to receive")
        return json.dumps(self.outbox.pop(0))

    def reply(self, body, ticket):
        if ticket is not None:
            body = dict(body, ticket=ticket)
        self.outbox.append(body)

    # requests
    def on_version(self, msg, t):
        body = {"event": "version", "name": "PPSSPP", "version": "v-fake"}
        if self.version_has_pid:
            body["pid"] = self.pid
        self.reply(body, t)

    def on_game_status(self, msg, t):
        self.reply({"event": "game.status", "game": {"id": "SYNTH0001"}, "paused": False}, t)

    def on_game_reset(self, msg, t):
        self.stepping = bool(msg.get("break"))
        self.buttons, self.stick = {}, None
        self.reply({"event": "game.reset"}, t)

    def on_cpu_status(self, msg, t):
        body = {"event": "cpu.status", "stepping": self.stepping, "paused": False, "pc": 0,
                "ticks": self.us * 222}
        if self.has_us:
            body["us"] = self.us
        self.reply(body, t)

    def on_replay_time_set(self, msg, t):
        self.rtc = msg["value"]
        self.reply({"event": "replay.time.set"}, t)

    def on_cpu_runUntilTime(self, msg, t):
        if not self.has_run_until:
            self.reply({"event": "error", "message": "Bad message: unknown event"}, t)
            return
        target = int(msg["us"])
        if target <= self.us:
            self.reply({"event": "error", "message": "Target time has already passed"}, t)
            return
        before = self.us
        self.us = max(self.us, target - self.stop_short_by + self.overshoot_by)
        self.reply({"event": "cpu.runUntilTime", "targetUs": target, "us": before}, t)
        self.outbox.append({"event": "cpu.stepping", "pc": 0, "ticks": self.us * 222})

    def on_input_buttons_send(self, msg, t):
        self.buttons.update(msg["buttons"])
        self.reply({"event": "input.buttons.send"}, t)

    def on_input_analog_send(self, msg, t):
        self.stick = (msg["x"], msg["y"])
        self.reply({"event": "input.analog.send"}, t)

    def on_gpu_buffer_screenshot(self, msg, t):
        assert msg["type"] == "base64"
        v = vblank_of(self.us)
        top = [(v & 0xFF, v >> 8, 0), (255 if self.buttons.get("cross") else 0, 7, 9)]
        top += [(1, 2, 3)] * (W - 2)
        bottom = [(50, 60, 70)] * W
        rows = [bottom, top]  # flipped: the last row first
        data = b"".join(bytes((b, g, r, 255)) for row in rows for (r, g, b) in row)
        self.reply({"event": "gpu.buffer.screenshot", "width": W, "height": H, "flipped": True,
                    "format": "B8G8R8A8_UNORM", "base64": base64.b64encode(data).decode()}, t)


def no_wait(_seconds):
    pass


class TestTiming(unittest.TestCase):
    def test_capture_is_half_a_period_after_its_vblank(self):
        for frame in (0, 1, 299, 1500, 2200, 3000):
            us = pr.capture_us(frame)
            self.assertEqual(us, round((frame + Fraction(1, 2)) * PERIOD))
            self.assertEqual(vblank_of(us), frame)

    def test_input_lands_in_the_period_before_its_vblank(self):
        self.assertEqual(pr.input_us(0), 1)
        self.assertGreater(pr.input_us(0), 0)
        self.assertEqual(vblank_of(pr.input_us(0)), 0)
        self.assertLess(pr.input_us(0), pr.capture_us(0))
        self.assertLess(pr.input_us(0), pr.input_us(1))
        for frame in (1, 2, 600, 1499):
            us = pr.input_us(frame)
            self.assertEqual(vblank_of(us), frame - 1, frame)
            self.assertGreater(Fraction(frame) * PERIOD - us, PERIOD / 3)

    def test_later_frame_input_times_match_main(self):
        expected = {1: 8342, 2: 25025, 10: 158492, 13: 208542,
                    600: 10001658, 1499: 24999975, 3000: 50041658}
        for frame, want in expected.items():
            self.assertEqual(pr.input_us(frame), want, frame)
        with self.assertRaises(ValueError):
            pr.input_us(-1)


class TestPadScript(unittest.TestCase):
    def test_table_grammar(self):
        rows = pr.parse_padscript("# heading\n\n10 4000 3\n20 0x8 1 # start\n30 CROSS+up 2 200 64\n")
        self.assertEqual(rows, [pr.PadRow(10, 0x4000, 3, None), pr.PadRow(20, 0x8, 1, None),
                                pr.PadRow(30, 0x4010, 2, (200, 64))])

    def test_refusals(self):
        for text, why in (("PRESS START 4\n", "route program"),
                          ("10 4000\n", "expected"),
                          ("10 4000 3 128\n", "expected"),
                          ("10 4000 3 300 1\n", "0-255"),
                          ("10 JUMP 3\n", "not a button name"),
                          ("10 0x 3\n", "not hex"),
                          ("10 123456789 3\n", "32 bits"),
                          ("10 1000000 3\n", "cannot press"),  # the UMD sensor bit
                          ("-1 4000 3\n", "route program"),
                          ("10 4000 x\n", "decimal")):
            with self.assertRaises(pr.RefError, msg=text) as cm:
                pr.parse_padscript(text)
            self.assertIn(why, str(cm.exception), text)
            if why == "route program":
                self.assertIn("driver cannot evaluate route conditions", str(cm.exception))

    def test_states_follow_the_runtime_rule(self):
        rows = [pr.PadRow(10, 0x4000, 5, None), pr.PadRow(12, 0x8, 1, (200, 100)),
                pr.PadRow(13, 0x10, 4, (10, 20)), pr.PadRow(40, 0x20, 0, None)]
        states = pr.pad_states(rows)
        c = (128, 128)
        self.assertEqual(states, [
            pr.PadState(0, 0, c),
            pr.PadState(10, 0x4000, c),
            pr.PadState(12, 0x4008, (200, 100)),
            pr.PadState(13, 0x4010, (10, 20)),  # the row that started last holds the stick
            pr.PadState(15, 0x10, (10, 20)),
            pr.PadState(17, 0, c),
        ])

    def test_same_frame_stick_rows_follow_the_runtime_tie_break(self):
        # sr_input_from_rows keeps the stick of the later row in file order when two
        # held rows start on the same vblank (f[i] >= f[stick_row]).
        rows = pr.parse_padscript("100 0 10 200 128\n100 0x4000 10 50 128\n")
        self.assertEqual(pr.pad_states(rows)[1], pr.PadState(100, 0x4000, (50, 128)))

    def test_non_ascii_digits_are_refused_not_a_traceback(self):
        for text in ("\u00b2 CROSS 4\n", "10 CROSS \u00b2\n", "10 CROSS 4 \u0661 128\n",
                     "\u0661\u0660 CROSS 4\n"):
            with self.assertRaises(pr.RefError, msg=text):
                pr.parse_padscript(text)

    def test_analog_round_trips_through_ppsspps_conversion(self):
        def f32(v):
            return struct.unpack("<f", struct.pack("<f", v))[0]

        for byte in range(256):
            x, y = f32(pr.analog_value(byte)), f32(pr.analog_value(byte, invert=True))
            self.assertTrue(-1.0 <= x <= 1.0 and -1.0 <= y <= 1.0)
            self.assertEqual(min(255, max(0, math.ceil(f32(x * 127.5) + 127.5))), byte)
            self.assertEqual(min(255, max(0, math.ceil(f32(-y * 127.5) + 127.5))), byte)


class TestPlan(unittest.TestCase):
    def test_presses_releases_and_captures_in_time_order(self):
        rows = pr.parse_padscript("10 CROSS 3\n")
        scenes = [pr.Scene("late", 20, None, 0, 0.0), pr.Scene("early", 9, None, 0, 0.0)]
        plan = pr.build_plan(rows, scenes)
        self.assertEqual([(a.kind, a.frame, a.buttons, a.scene) for a in plan], [
            ("input", 0, (("cross", False),), ""),
            ("capture", 9, (), "early"),
            ("input", 10, (("cross", True),), ""),
            ("input", 13, (("cross", False),), ""),
            ("capture", 20, (), "late"),
        ])
        self.assertEqual(plan[0].stick, (128, 128))
        self.assertTrue(all(a.us == pr.input_us(a.frame) for a in plan if a.kind == "input"))
        self.assertTrue(all(a.us == pr.capture_us(a.frame) for a in plan if a.kind == "capture"))

    def test_only_the_scripts_buttons_are_sent(self):
        plan = pr.build_plan(pr.parse_padscript("5 START 1\n"), [])
        sent = {k for a in plan for k, _ in a.buttons}
        self.assertEqual(sent, {"start"})

    def test_a_capture_precedes_an_input_at_the_same_time(self):
        plan = pr.build_plan(pr.parse_padscript("8 CROSS 1\n"), [pr.Scene("s", 7, None, 0, 0.0)])
        same = [a for a in plan if a.us == pr.capture_us(7)]
        self.assertEqual([a.kind for a in same], ["capture", "input"])

    def test_frame_zero_input_plan_has_only_positive_times(self):
        rows = pr.parse_padscript("0 CROSS 3\n")
        scenes = [pr.Scene("boot", 0, None, 0, 0.0), pr.Scene("after", 3, None, 0, 0.0)]
        plan = pr.build_plan(rows, scenes)
        self.assertTrue(all(a.us > 0 for a in plan), [a.us for a in plan])
        self.assertEqual([(a.kind, a.frame, a.us, a.buttons, a.scene) for a in plan], [
            ("input", 0, 1, (("cross", True),), ""),
            ("capture", 0, 8342, (), "boot"),
            ("input", 3, 41708, (("cross", False),), ""),
            ("capture", 3, 58392, (), "after"),
        ])


class TestLaunch(unittest.TestCase):
    def test_ini_pins_the_debugger_port_and_renderer(self):
        ini = pr.effective_ini(5555, {"Graphics": {"SoftwareRenderer": "False"},
                                      "General": {"RemoteISOPort": "1"}})
        self.assertEqual(ini["General"]["RemoteISOPort"], "5555")
        self.assertEqual(ini["General"]["RemoteDebuggerOnStartup"], "True")
        self.assertEqual(ini["General"]["CheckForNewVersion"], "False")
        self.assertEqual(ini["Graphics"]["SoftwareRenderer"], "False")  # a scene may override
        text = pr.render_ini(ini)
        self.assertIn("[General]\n", text)
        self.assertIn("RemoteISOPort = 5555\n", text)
        with self.assertRaises(pr.RefError):
            pr.effective_ini(1, {"General": {"RemoteDebuggerOnStartup": "False"}})

    def test_command_line(self):
        cmd = pr.build_command(Path("C:/p/PPSSPPWindows64.exe"), Path("C:/w/a.ini"), Path("D:/g.iso"))
        self.assertEqual(cmd, [str(Path("C:/p/PPSSPPWindows64.exe")),
                               f"--appendconfig={Path('C:/w/a.ini')}", str(Path("D:/g.iso"))])

    def test_missing_ppsspp_is_not_run(self):
        with self.assertRaises(pr.NotRun) as cm:
            pr.resolve_ppsspp(None, {})
        self.assertEqual(cm.exception.reason, "no-ppsspp")
        with self.assertRaises(pr.NotRun) as cm:
            pr.resolve_ppsspp(None, {"PPSSPP_EXE": str(Path(tempfile.gettempdir()) / "nope.exe")})
        self.assertEqual(cm.exception.reason, "no-ppsspp")


class TestDrive(unittest.TestCase):
    def plan(self):
        rows = pr.parse_padscript("10 CROSS 3\n")
        return pr.build_plan(rows, [pr.Scene("before", 11, None, 0, 0.0),
                                    pr.Scene("held", 12, None, 0, 0.0),
                                    pr.Scene("after", 13, None, 0, 0.0)])

    def drive(self, fake, plan=None):
        return pr.drive(pr.Debugger(fake), plan or self.plan(), 4242, 1325376000, 60,
                        pause=no_wait)

    def test_frames_and_presses_land_where_the_plan_says(self):
        fake = FakePPSSPP(boot_us=500)
        result = self.drive(fake)
        self.assertEqual(fake.rtc, 1325376000)
        self.assertEqual(result.base_us, 500)
        got = {s.scene: s for s in result.shots}
        self.assertEqual(set(got), {"before", "held", "after"})
        for shot in result.shots:
            px = shot.picture.pixels
            # boot_us shifts the fake's clock; the driver plans from the boot stop.
            self.assertEqual(vblank_of(shot.us), shot.frame)
            self.assertEqual(px[W * 3:W * 3 + 3], bytes((50, 60, 70)))  # flip: bottom row last
        held = [s.picture.pixels[3] for s in (got["before"], got["held"], got["after"])]
        self.assertEqual(held, [255, 255, 0])  # cross held for vblanks 10..12
        sends = [(us, p["buttons"]) for e, us, p in fake.log if e == "input.buttons.send"]
        self.assertEqual([vblank_of(us - 500) + 1 for us, b in sends if b.get("cross")], [10])
        self.assertEqual([vblank_of(us - 500) + 1 for us, b in sends[1:] if not b.get("cross")], [13])

    def test_bgra_channels_are_read_in_order(self):
        fake = FakePPSSPP()
        shot = self.drive(fake, pr.build_plan([], [pr.Scene("v300", 300, None, 0, 0.0)])).shots[0]
        self.assertEqual(shot.picture.pixels[0:3], bytes((300 & 0xFF, 300 >> 8, 0)))
        self.assertEqual(shot.picture.pixels[3:6], bytes((0, 7, 9)))

    def test_a_non_numeric_debugger_pid_is_a_capture_failure(self):
        with self.assertRaisesRegex(pr.CaptureFailed, "process"):
            self.drive(FakePPSSPP(pid="\u00b2"))

    def test_an_old_ppsspp_is_not_run(self):
        for fake, missing in ((FakePPSSPP(version_has_pid=False), "process id"),
                              (FakePPSSPP(has_run_until=False), "cpu.runUntilTime"),
                              (FakePPSSPP(has_us=False), "cpu.status")):
            with self.subTest(missing=missing):
                with self.assertRaises(pr.NotRun) as cm:
                    self.drive(fake)
                self.assertEqual(cm.exception.reason, "ppsspp-too-old")
                self.assertIn(missing, cm.exception.detail)
                self.assertIn("PPSSPP 2.0 or later", cm.exception.detail)

    def test_another_process_on_the_port_fails(self):
        with self.assertRaisesRegex(pr.CaptureFailed, "not the PPSSPP the driver started"):
            self.drive(FakePPSSPP(pid=1))

    def test_an_early_stop_fails(self):
        with self.assertRaisesRegex(pr.CaptureFailed, "before the"):
            self.drive(FakePPSSPP(stop_short_by=pr.CLOCK_SLACK_US + 1))

    def test_clock_rounding_short_of_the_deadline_is_accepted(self):
        # A real PPSSPP development build stopped 1 us short of a 15 s deadline: its reported time
        # truncates to whole microseconds when its clock rebases.
        fake = FakePPSSPP(stop_short_by=1)
        result = self.drive(fake)
        self.assertEqual(result.max_early_us, 1)
        self.assertEqual(result.max_late_us, 0)
        self.assertEqual([s.frame for s in result.shots], [s.frame for s in self.drive(FakePPSSPP()).shots])

    def test_a_stop_past_the_next_vblank_fails(self):
        result = self.drive(FakePPSSPP(overshoot_by=pr.LATE_LIMIT_US))
        self.assertEqual(result.max_late_us, pr.LATE_LIMIT_US)
        with self.assertRaisesRegex(pr.CaptureFailed, "past the next vblank"):
            self.drive(FakePPSSPP(overshoot_by=pr.LATE_LIMIT_US + 1))

    def test_plan_in_the_past_is_refused_before_anything_is_sent(self):
        bad_plans = (
            ("at-reset", [pr.Action(0, "input", 0, buttons=(("cross", True),))],
             r"input v0.*0 us"),
            ("negative", [pr.Action(-5, "input", 0, buttons=(("cross", True),))],
             r"input v0.*-5 us"),
            ("out-of-order", [pr.Action(100, "input", 1, buttons=(("cross", True),)),
                              pr.Action(50, "input", 2, buttons=(("cross", False),))],
             r"input v2.*50 us.*100 us"),
        )
        for label, plan, pattern in bad_plans:
            with self.subTest(case=label):
                fake = FakePPSSPP()
                with self.assertRaisesRegex(pr.RefError, pattern):
                    self.drive(fake, plan)
                self.assertEqual(fake.log, [])

    def test_runtime_overshoot_past_next_input_refuses_before_sending(self):
        fake = FakePPSSPP(overshoot_by=100)
        plan = [
            pr.Action(10, "input", 0, buttons=(("cross", True),)),
            pr.Action(20, "input", 1, buttons=(("cross", False),)),
        ]
        with self.assertRaisesRegex(pr.CaptureFailed, r"input v1.*20 us.*110 us"):
            self.drive(fake, plan)
        run_calls = [p for e, _, p in fake.log if e == "cpu.runUntilTime"]
        send_calls = [p["buttons"] for e, _, p in fake.log if e == "input.buttons.send"]
        self.assertEqual(run_calls, [{"us": 10}])
        self.assertEqual(send_calls, [{"cross": True}])

    def test_same_timestamp_capture_and_input_share_one_run_until_time(self):
        fake = FakePPSSPP()
        plan = pr.build_plan(pr.parse_padscript("8 CROSS 1\n"), [pr.Scene("s", 7, None, 0, 0.0)])
        result = self.drive(fake, plan)
        self.assertEqual(len(result.shots), 1)
        run_targets = [p["us"] for e, _, p in fake.log if e == "cpu.runUntilTime"]
        self.assertEqual(run_targets, sorted(set(run_targets)))
        self.assertEqual(run_targets[0], 1)


class TestCaptureAndCompare(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        (self.dir / "game.iso").write_bytes(b"synthetic")
        (self.dir / "route.pad").write_text("10 CROSS 3\n")

    def tearDown(self):
        self.tmp.cleanup()

    def scene_file(self, **extra):
        doc = {"title": "SYNTH", "disc": "game.iso", "pad": "route.pad", "out": "ref",
               "scenes": [{"name": "menu", "frame": 12, "nakagawa": "nk_v12.ppm",
                           "threshold": 0, "max_percent": 0.0}]}
        doc.update(extra)
        path = self.dir / "scenes.json"
        path.write_text(json.dumps(doc))
        return path

    def fake_runner(self, pictures):
        calls = iter(pictures)

        def runner(exe, sf, plan, work):
            self.assertTrue(work.is_dir())
            picture = next(calls)
            shots = [pr.Shot(a.scene, a.frame, a.us, picture) for a in plan if a.kind == "capture"]
            return pr.DriveResult("v-fake", 0, shots), pr.effective_ini(1234, sf.ini)
        return runner

    def test_agreeing_runs_store_a_png_reference_with_a_sidecar(self):
        sf = pr.load_scene_file(self.scene_file())
        pic = solid((10, 20, 30))
        out = pr.capture(sf, Path("ppsspp.exe"), 2, False, runner=self.fake_runner([pic, pic]))
        self.assertEqual(out, [("menu", "CAPTURED 4x2 v12 (2 runs)")])
        ref = self.dir / "ref" / "menu.png"
        w, h, rows = pngcmp.decode(ref)
        self.assertEqual((w, h, b"".join(rows)), (W, H, pic.pixels))
        meta = json.loads((self.dir / "ref" / "menu.png.json").read_text())
        self.assertEqual(meta["sha256"], hashlib.sha256(pic.pixels).hexdigest())
        self.assertEqual((meta["frame"], meta["rtc"], meta["runs"]), (12, pr.DEFAULT_RTC, 2))
        self.assertNotIn("RemoteISOPort", meta["ini"]["General"])
        with self.assertRaisesRegex(pr.RefError, "--replace"):
            pr.capture(sf, Path("ppsspp.exe"), 1, False, runner=self.fake_runner([pic]))

    def test_a_failed_replace_keeps_the_whole_previous_reference_set(self):
        scenes = [{"name": "menu", "frame": 12}, {"name": "title", "frame": 13}]
        sf = pr.load_scene_file(self.scene_file(scenes=scenes))
        old, new = solid((1, 1, 1)), solid((9, 9, 9))
        pr.capture(sf, Path("ppsspp.exe"), 1, False, runner=self.fake_runner([old]))
        before = {path.name: path.read_bytes() for path in (self.dir / "ref").iterdir()}
        real_write_png = pr.write_png
        calls = []

        def failing_write_png(path, picture):
            calls.append(path)
            if len(calls) == 2:
                raise OSError(28, "No space left on device")
            real_write_png(path, picture)

        with patch.object(pr, "write_png", side_effect=failing_write_png), \
                self.assertRaises(OSError):
            pr.capture(sf, Path("ppsspp.exe"), 1, True, runner=self.fake_runner([new]))
        after = {path.name: path.read_bytes() for path in (self.dir / "ref").iterdir()}
        self.assertEqual(after, before)

    def test_disagreeing_runs_store_nothing(self):
        sf = pr.load_scene_file(self.scene_file())
        old = solid((1, 1, 1))
        (self.dir / "ref").mkdir()
        pr.write_png(self.dir / "ref" / "menu.png", old)
        out = pr.capture(sf, Path("ppsspp.exe"), 2, True,
                         runner=self.fake_runner([solid((1, 2, 3)), solid((1, 2, 4))]))
        self.assertTrue(out[0][1].startswith("FAIL nondeterministic"))
        self.assertFalse((self.dir / "ref" / "menu.png").exists())

    def test_missing_disc_or_pad_is_not_run(self):
        sf = pr.load_scene_file(self.scene_file(disc="missing.iso"))
        with self.assertRaises(pr.NotRun) as cm:
            pr.capture(sf, Path("ppsspp.exe"), 1, False, runner=self.fake_runner([]))
        self.assertEqual(cm.exception.reason, "no-disc")
        sf = pr.load_scene_file(self.scene_file(pad="missing.pad"))
        with self.assertRaises(pr.NotRun) as cm:
            pr.capture(sf, Path("ppsspp.exe"), 1, False, runner=self.fake_runner([]))
        self.assertEqual(cm.exception.reason, "no-pad")

    def write_reference(self, sf, picture, **meta):
        """A reference as capture stores it: the PNG and its sidecar."""
        ref = self.dir / "ref" / "menu.png"
        ref.parent.mkdir(exist_ok=True)
        pr.write_png(ref, picture)
        settings = {section: {k: v for k, v in kv.items() if k != "RemoteISOPort"}
                    for section, kv in pr.effective_ini(1234, sf.ini).items()}
        sidecar = {"tool": pr.TOOL_NAME, "tool_version": pr.TOOL_VERSION,
                   "ppsspp_version": "v-fake", "title": sf.title, "frame": 12,
                   "emulated_us": 0, "rtc": sf.rtc, "runs": 1, "width": picture.width,
                   "height": picture.height,
                   "sha256": hashlib.sha256(picture.pixels).hexdigest(), "ini": settings}
        sidecar.update(meta)
        Path(str(ref) + ".json").write_text(json.dumps(sidecar), encoding="utf-8")
        return ref

    def compare_with(self, reference, capture, **scene):
        doc_scene = {"name": "menu", "frame": 12, "nakagawa": "nk_v12.ppm"}
        doc_scene.update(scene)
        sf = pr.load_scene_file(self.scene_file(scenes=[doc_scene]))
        (self.dir / "ref").mkdir(exist_ok=True)
        if reference is not None:
            self.write_reference(sf, reference)
        if capture is not None:
            write_ppm(self.dir / "nk_v12.ppm", capture)
        return pr.compare(sf, self.dir / "ref" / "diff")[0]

    def test_a_reference_whose_sidecar_does_not_match_the_scene_is_stale(self):
        base = solid((100, 100, 100))
        write_ppm(self.dir / "nk_v12.ppm", base)
        sf = pr.load_scene_file(self.scene_file(
            scenes=[{"name": "menu", "frame": 12, "nakagawa": "nk_v12.ppm"}]))
        for meta in ({"frame": 11}, {"rtc": sf.rtc + 1}, {"sha256": "0" * 64},
                     {"ini": {"General": {}}}):
            with self.subTest(meta=meta):
                self.write_reference(sf, base, **meta)
                grade = pr.compare(sf, None)[0]
                self.assertEqual(grade.status, pr.FAIL)
                self.assertIn("stale-reference", grade.detail)
        ref = self.write_reference(sf, base)
        Path(str(ref) + ".json").unlink()
        grade = pr.compare(sf, None)[0]
        self.assertEqual(grade.status, pr.FAIL)
        self.assertIn("stale-reference", grade.detail)
        self.write_reference(sf, base)
        self.assertEqual(pr.compare(sf, None)[0].status, pr.PASS)

    def test_scene_names_that_differ_only_in_case_are_refused(self):
        with self.assertRaisesRegex(pr.RefError, "repeat"):
            pr.load_scene_file(self.scene_file(scenes=[{"name": "Title", "frame": 1},
                                                       {"name": "title", "frame": 2}]))

    def test_pass_fail_no_reference_and_not_run(self):
        base = solid((100, 100, 100))
        g = self.compare_with(base, base)
        self.assertEqual((g.status, g.diff), (pr.PASS, None))
        self.assertIn("0.00% over=0/8", g.detail)

        changed = bytearray(base.pixels)
        changed[3:6] = bytes((100, 100, 200))
        g = self.compare_with(base, picture_gate.Frame(W, H, bytes(changed)), threshold=36)
        self.assertEqual(g.status, pr.FAIL)
        self.assertIn("12.5000% over=1/8", g.detail)
        w, h, rows = pngcmp.decode(g.diff)
        diff = b"".join(rows)
        self.assertEqual(diff[3:6], bytes(pr.DIFF_MARK))
        self.assertEqual(diff[0:3], bytes((33, 33, 33)))  # the capture dimmed to a third

        g = self.compare_with(base, picture_gate.Frame(W, H, bytes(changed)), threshold=36,
                              max_percent=12.5)
        self.assertEqual(g.status, pr.PASS)
        g = self.compare_with(base, picture_gate.Frame(W, H, bytes(changed)), threshold=200)
        self.assertEqual(g.status, pr.PASS)  # under the threshold: differing, not over
        self.assertIn("differing=1", g.detail)

        (self.dir / "ref" / "menu.png").unlink()
        self.assertEqual(self.compare_with(None, base).status, pr.NO_REFERENCE)
        (self.dir / "nk_v12.ppm").unlink()
        g = self.compare_with(base, None)
        self.assertEqual(g.status, pr.NOT_RUN)
        self.assertTrue(g.detail.startswith("no-capture"))

    def test_a_size_mismatch_fails(self):
        g = self.compare_with(solid((5, 5, 5)), solid((5, 5, 5), w=W + 1))
        self.assertEqual(g.status, pr.FAIL)
        self.assertIn("size-mismatch", g.detail)

    def test_summary_never_passes_a_missing_result(self):
        grades = [pr.Grade("a", 1, pr.PASS)]
        self.assertEqual(pr.summary(grades)[1], pr.EXIT_OK)
        self.assertEqual(pr.summary(grades + [pr.Grade("b", 1, pr.NO_REFERENCE)])[1], pr.EXIT_NOT_PROVEN)
        self.assertEqual(pr.summary(grades + [pr.Grade("b", 1, pr.NOT_RUN)])[1], pr.EXIT_NOT_PROVEN)
        self.assertEqual(pr.summary(grades + [pr.Grade("b", 1, pr.NOT_RUN), pr.Grade("c", 1, pr.FAIL)])[1],
                         pr.EXIT_FAIL)
        self.assertIn("not a hardware oracle", pr.summary(grades)[0])

    def test_the_command_line_reports_not_run(self):
        path = self.scene_file()
        out = io.StringIO()
        with patch.dict(os.environ, {"PPSSPP_EXE": ""}), contextlib.redirect_stdout(out):
            self.assertEqual(pr.main(["capture", str(path), "--allow-ppsspp-registration"]),
                             pr.EXIT_NOT_PROVEN)
        self.assertIn("NOT_RUN no-ppsspp", out.getvalue())
        exe = self.dir / "PPSSPPWindows64.exe"
        exe.write_bytes(b"")
        out = io.StringIO()
        with patch.dict(os.environ, {"PPSSPP_EXE": str(exe)}), contextlib.redirect_stdout(out):
            self.assertEqual(pr.main(["capture", str(path)]), pr.EXIT_NOT_PROVEN)
        self.assertIn("NOT_RUN registration-not-accepted", out.getvalue())
        self.assertIn("report.ppsspp.org", out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(pr.main(["capture", str(self.scene_file(disc="gone.iso")), "--ppsspp",
                                      str(exe), "--allow-ppsspp-registration"]), pr.EXIT_NOT_PROVEN)
        self.assertIn("NOT_RUN no-disc", out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(pr.main(["compare", str(self.scene_file())]), pr.EXIT_NOT_PROVEN)
        self.assertIn("PPSSPP_REF menu v12: NO_REFERENCE", out.getvalue())

    def test_capture_refusal_without_flag_names_lan_debugger_and_memory_access(self):
        path = self.scene_file()
        exe = self.dir / "PPSSPPWindows64.exe"
        exe.write_bytes(b"")
        out = io.StringIO()
        with patch.dict(os.environ, {"PPSSPP_EXE": str(exe)}), contextlib.redirect_stdout(out):
            self.assertEqual(pr.main(["capture", str(path)]), pr.EXIT_NOT_PROVEN)
        refusal = " ".join(out.getvalue().split())
        self.assertIn("NOT_RUN registration-not-accepted", refusal)
        self.assertIn("report.ppsspp.org", refusal)
        self.assertIn("listens on every network interface of this computer", refusal)
        self.assertIn("reading and writing the game's memory", refusal)
        self.assertIn("other devices on the same network can reach it", refusal)
        self.assertIn("trusted network or with the host firewall blocking inbound connections to PPSSPP", refusal)

    def test_capture_flag_help_names_lan_debugger_and_memory_access(self):
        out = io.StringIO()
        with self.assertRaises(SystemExit) as cm, contextlib.redirect_stdout(out):
            pr.main(["capture", "--help"])
        self.assertEqual(cm.exception.code, 0)
        help_text = " ".join(out.getvalue().split())
        self.assertIn("--allow-ppsspp-registration", help_text)
        self.assertIn("report.ppsspp.org", help_text)
        self.assertIn("listens on every network interface of this computer", help_text)
        self.assertIn("reading and writing the game's memory", help_text)
        self.assertIn("other devices on the same network can reach it", help_text)
        self.assertIn("trusted network or with the host firewall blocking inbound connections to PPSSPP", help_text)

    def test_plan_prints_the_timeline(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(pr.main(["plan", str(self.scene_file()), "--ppsspp", "PPSSPP.exe"]), 0)
        text = out.getvalue()
        self.assertIn("--appendconfig=", text)
        self.assertIn("input cross=on", text)
        self.assertIn("capture menu", text)

    def test_scene_file_refusals(self):
        bad = ({"scenes": []}, {"scenes": [{"name": "../x", "frame": 1}]},
               {"scenes": [{"name": "a", "frame": -1}]},
               {"scenes": [{"name": "a", "frame": 1}, {"name": "a", "frame": 2}]},
               {"scenes": [{"name": "a", "frame": 1, "max_percent": 101}]},
               {"rtc": -5}, {"surprise": 1}, {"ini": {"General": {"K": "a\nb"}}},
               {"out": str(pr.ROOT / "docs" / "refs")})
        for extra in bad:
            with self.assertRaises(pr.RefError, msg=extra):
                pr.load_scene_file(self.scene_file(**extra))
        # build/ is ignored, so a reference may sit there
        pr.load_scene_file(self.scene_file(out=str(pr.ROOT / "build" / "ppsspp-ref-test")))

    def test_ini_names_refuse_line_breaks_controls_and_section_brackets(self):
        bad_ini = (
            {"General]\n[Injected": {"Enabled": "True"}},
            {"General\x00": {"Enabled": "True"}},
            {"General": {"Safe\nRemoteDebuggerOnStartup": "True"}},
            {"General": {"Safe\x7f": "True"}},
        )
        for ini in bad_ini:
            with self.subTest(ini=ini), self.assertRaises(pr.RefError):
                pr.load_scene_file(self.scene_file(ini=ini))

    def test_ini_values_refuse_control_characters(self):
        with self.assertRaises(pr.RefError):
            pr.load_scene_file(self.scene_file(ini={"General": {"Enabled": "before\x00after"}}))

    def test_a_diff_folder_inside_the_checkout_is_refused(self):
        sf = pr.load_scene_file(self.scene_file())
        with self.assertRaises(pr.RefError):
            pr.compare(sf, pr.ROOT / "docs")

    def test_checkout_guard_imports_picture_gate_public_helper(self):
        self.assertIs(pr.inside_tracked_checkout, pr.picture_gate.inside_tracked_checkout)
        src = (pr.ROOT / "tools" / "ppsspp_ref.py").read_text(encoding="utf-8")
        self.assertNotIn("picture_gate._inside_checkout", src)


class TestWebSocket(unittest.TestCase):
    """The client against an in-process peer over a local socket pair (no network)."""

    def serve(self, script):
        client, server = socket.socketpair()
        client.settimeout(10)
        server.settimeout(10)
        box = {}

        def run():
            try:
                box["result"] = script(server)
            except Exception as exc:  # surfaced by the test
                box["error"] = exc
            finally:
                server.close()
        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        return client, thread, box

    @staticmethod
    def receive(server, size):
        """recv() that ends at end of stream instead of returning b"" forever."""
        chunk = server.recv(size)
        if not chunk:
            raise ConnectionError("the client closed the connection early")
        return chunk

    @staticmethod
    def read_request(server):
        data = b""
        while b"\r\n\r\n" not in data:
            data += TestWebSocket.receive(server, 4096)
        head = data.split(b"\r\n\r\n")[0].decode()
        headers = {k.lower(): v.strip() for k, _, v in (l.partition(":") for l in head.split("\r\n")[1:])}
        return head.split("\r\n")[0], headers

    @staticmethod
    def accept_reply(key, accept=None):
        accept = accept or base64.b64encode(hashlib.sha1(key.encode() + pr._WS_GUID).digest()).decode()
        return ("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept}\r\nSec-WebSocket-Protocol: debugger.ppsspp.org\r\n\r\n").encode()

    @staticmethod
    def frame(opcode, payload, fin=True, masked=False):
        n = len(payload)
        b0 = (0x80 if fin else 0) | opcode
        if n < 126:
            head = struct.pack("!BB", b0, (0x80 if masked else 0) | n)
        elif n < 65536:
            head = struct.pack("!BBH", b0, (0x80 if masked else 0) | 126, n)
        else:
            head = struct.pack("!BBQ", b0, (0x80 if masked else 0) | 127, n)
        if masked:
            key = b"\x01\x02\x03\x04"
            return head + key + pr.mask_payload(payload, key)
        return head + payload

    @staticmethod
    def read_client_frame(server):
        def need(n):
            buf = b""
            while len(buf) < n:
                buf += TestWebSocket.receive(server, n - len(buf))
            return buf
        b0, b1 = need(2)
        assert b1 & 0x80, "client frames must be masked"
        n = b1 & 0x7F
        if n == 126:
            (n,) = struct.unpack("!H", need(2))
        elif n == 127:
            (n,) = struct.unpack("!Q", need(8))
        key = need(4)
        return b0 & 0x0F, pr.mask_payload(need(n), key)

    def test_the_peer_helpers_stop_at_end_of_stream(self):
        # A client that closes early must end the peer script, not spin it on recv() == b"".
        for helper in (self.read_request, self.read_client_frame):
            with self.subTest(helper=helper.__name__):
                client, server = socket.socketpair()
                server.settimeout(10)
                client.close()
                box = {}

                def run(helper=helper, server=server, box=box):
                    try:
                        helper(server)
                    except ConnectionError as exc:
                        box["error"] = exc
                thread = threading.Thread(target=run, daemon=True)
                thread.start()
                thread.join(10)
                server.close()
                self.assertFalse(thread.is_alive(), "the helper spun on end of stream")
                self.assertIsInstance(box.get("error"), ConnectionError)

    def test_handshake_fragments_ping_and_large_messages(self):
        big = json.dumps({"event": "gpu.buffer.screenshot", "base64": "A" * 70000})

        def script(server):
            line, headers = self.read_request(server)
            assert line == "GET /debugger HTTP/1.1", line
            assert headers["sec-websocket-protocol"] == "debugger.ppsspp.org"
            server.sendall(self.accept_reply(headers["sec-websocket-key"]))
            data = big.encode()
            server.sendall(self.frame(0x1, data[:40000], fin=False) + self.frame(0x9, b"hi")
                           + self.frame(0x0, data[40000:]))
            pong = self.read_client_frame(server)
            sent = self.read_client_frame(server)
            return pong, sent

        client, thread, box = self.serve(script)
        ws = pr.WebSocket.handshake(client, "127.0.0.1:1", pr.DEBUGGER_PATH, pr.DEBUGGER_PROTOCOL)
        self.assertEqual(ws.recv_text(10), big)
        ws.send_text('{"event":"cpu.status","ticket":"nk1"}')
        thread.join(10)
        client.close()
        self.assertFalse(thread.is_alive(), "the peer script did not finish")
        self.assertNotIn("error", box)
        pong, sent = box["result"]
        self.assertEqual(pong, (0xA, b"hi"))
        self.assertEqual(sent, (0x1, b'{"event":"cpu.status","ticket":"nk1"}'))

    def test_a_wrong_accept_key_is_refused(self):
        def script(server):
            _, headers = self.read_request(server)
            server.sendall(self.accept_reply(headers["sec-websocket-key"], accept="d3Jvbmc="))

        client, thread, _ = self.serve(script)
        with self.assertRaisesRegex(pr.CaptureFailed, "Accept"):
            pr.WebSocket.handshake(client, "127.0.0.1:1", pr.DEBUGGER_PATH, pr.DEBUGGER_PROTOCOL)
        thread.join(10)
        client.close()

    def test_a_masked_server_frame_is_refused(self):
        def script(server):
            _, headers = self.read_request(server)
            server.sendall(self.accept_reply(headers["sec-websocket-key"])
                           + self.frame(0x1, b"{}", masked=True))

        client, thread, _ = self.serve(script)
        ws = pr.WebSocket.handshake(client, "127.0.0.1:1", pr.DEBUGGER_PATH, pr.DEBUGGER_PROTOCOL)
        with self.assertRaisesRegex(pr.CaptureFailed, "masked"):
            ws.recv_text(10)
        thread.join(10)
        client.close()

    def test_a_silent_debugger_times_out_as_capture_failure(self):
        client, peer = socket.socketpair()
        try:
            ws = pr.WebSocket(client)
            with self.assertRaisesRegex(pr.CaptureFailed, "did not answer"):
                ws.recv_text(0.01)
        finally:
            client.close()
            peer.close()

    def test_a_reset_debugger_connection_is_a_capture_failure(self):
        class ResetSocket:
            def settimeout(self, timeout):
                self.timeout = timeout

            def recv(self, _size):
                raise ConnectionResetError("peer reset")

        with self.assertRaisesRegex(pr.CaptureFailed, "lost"):
            pr.WebSocket(ResetSocket()).recv_text(1)

    def test_the_client_only_dials_loopback(self):
        seen = []

        def fake_connect(address, timeout=None):
            seen.append(address)
            raise OSError("refused")

        with patch.object(pr.socket, "create_connection", fake_connect):
            with self.assertRaises(OSError):
                pr.WebSocket.connect(4321, timeout=1)
        self.assertEqual(seen, [("127.0.0.1", 4321)])


class TestDebuggerProtocol(unittest.TestCase):
    def test_tickets_match_answers_and_broadcasts_wait(self):
        class Scripted:
            def __init__(self):
                self.sent = []
                self.inbox = []

            def send_text(self, text):
                msg = json.loads(text)
                self.sent.append(msg)
                self.inbox += [{"event": "log", "message": "x"},
                               {"event": msg["event"], "ticket": msg["ticket"], "ok": 1}]

            def recv_text(self, timeout):
                return json.dumps(self.inbox.pop(0))

        t = Scripted()
        dbg = pr.Debugger(t)
        self.assertEqual(dbg.request("game.status")["ok"], 1)
        self.assertEqual([e["event"] for e in dbg.events], ["log"])
        self.assertEqual(dbg.wait_event("log", 1)["message"], "x")
        self.assertEqual(t.sent[0]["ticket"], "nk1")

    def test_an_error_answer_raises(self):
        fake = FakePPSSPP()
        with self.assertRaisesRegex(pr.DebuggerError, "unknown event"):
            pr.Debugger(fake).request("no.such.event")


class TestDecodeScreenshot(unittest.TestCase):
    @staticmethod
    def _msg(width, height, fmt, raw, flipped=False):
        return {
            "width": width,
            "height": height,
            "format": fmt,
            "flipped": flipped,
            "base64": base64.b64encode(raw).decode("ascii"),
        }

    def test_16bit_formats_decode_with_bit_replication(self):
        # Each tuple: (format_name, [red, green, blue, black, white, mixed] uint16 words,
        #              expected RGB for the mixed pixel).
        # Bit replication:
        #   4-bit: (v << 4) | v           -> 0xA->170, 0x5->85, 0xC->204
        #   5-bit: (v << 3) | (v >> 2)    -> 21->173, 13->107, 9->74
        #   6-bit: (v << 2) | (v >> 4)    -> 42->170
        cases = (
            # Native PSP display formats (GEBufferFormat 5650 / 5551 / 4444)
            ("B5G6R5_UNORM_PACK16",
             [0x001F, 0x07E0, 0xF800, 0x0000, 0xFFFF,
              (21 << 0) | (42 << 5) | (9 << 11)],
             (173, 170, 74)),
            ("A1B5G5R5_UNORM_PACK16",
             [0x801F, 0x03E0, 0xFC00, 0x8000, 0x7FFF,
              (21 << 0) | (13 << 5) | (9 << 10) | (1 << 15)],
             (173, 107, 74)),
            ("A4B4G4R4_UNORM_PACK16",
             [0xF00F, 0x00F0, 0xAF00, 0xF000, 0x0FFF,
              (0xA << 0) | (0x5 << 4) | (0xC << 8) | (0x7 << 12)],
             (170, 85, 204)),
            # PPSSPP reversed / BGRA 16-bit color variants (GPUDebugBufferFormat)
            ("R5G6B5_UNORM_PACK16",
             [0xF800, 0x07E0, 0x001F, 0x0000, 0xFFFF,
              (9 << 0) | (42 << 5) | (21 << 11)],
             (173, 170, 74)),
            ("R5G5B5A1_UNORM_PACK16",
             [0xF801, 0x07C0, 0x003F, 0x0001, 0xFFFE,
              (1 << 0) | (9 << 1) | (13 << 6) | (21 << 11)],
             (173, 107, 74)),
            ("R4G4B4A4_UNORM_PACK16",
             [0xF00F, 0x0F00, 0x00FA, 0x000F, 0xFFF0,
              (0x7 << 0) | (0xC << 4) | (0x5 << 8) | (0xA << 12)],
             (170, 85, 204)),
            ("A1R5G5B5_UNORM_PACK16",
             [0xFC00, 0x03E0, 0x801F, 0x8000, 0x7FFF,
              (9 << 0) | (13 << 5) | (21 << 10) | (1 << 15)],
             (173, 107, 74)),
            ("A4R4G4B4_UNORM_PACK16",
             [0xAF00, 0x00F0, 0xF00F, 0xF000, 0x0FFF,
              (0xC << 0) | (0x5 << 4) | (0xA << 8) | (0x7 << 12)],
             (170, 85, 204)),
        )
        for fmt, words, mixed_rgb in cases:
            with self.subTest(fmt=fmt):
                raw = struct.pack("<6H", *words)
                frame = pr.decode_screenshot(self._msg(3, 2, fmt, raw))
                want = bytes(
                    (255, 0, 0) + (0, 255, 0) + (0, 0, 255)
                    + (0, 0, 0) + (255, 255, 255) + mixed_rgb
                )
                self.assertEqual((frame.width, frame.height, frame.pixels), (3, 2, want))

    def test_16bit_flipped_rows_are_inverted(self):
        # Row 0 in buffer (bottom on screen): pure blue; row 1 in buffer (top on screen): pure red.
        raw = struct.pack("<2H", 0x7C00, 0x001F)
        frame = pr.decode_screenshot(self._msg(1, 2, "A1B5G5R5_UNORM_PACK16", raw, flipped=True))
        self.assertEqual(frame.pixels, bytes((255, 0, 0, 0, 0, 255)))

    def test_16bit_wrong_byte_count_is_refused_with_numbers(self):
        for nbytes in (10, 14):
            with self.subTest(nbytes=nbytes):
                msg = self._msg(3, 2, "A1B5G5R5_UNORM_PACK16", b"\x00" * nbytes)
                with self.assertRaisesRegex(pr.CaptureFailed, rf"{nbytes} bytes.*3x2x2"):
                    pr.decode_screenshot(msg)

    def test_unknown_format_is_refused_by_name(self):
        for fmt in ("D16", "UNDEFINED", "R5G5B5X1_UNORM_PACK16"):
            with self.subTest(fmt=fmt):
                msg = self._msg(1, 1, fmt, b"\x00\x00")
                with self.assertRaisesRegex(pr.CaptureFailed, fmt):
                    pr.decode_screenshot(msg)

    def test_existing_24_and_32bit_paths_are_unchanged(self):
        rgba = bytes((10, 20, 30, 255, 40, 50, 60, 128))
        bgra = bytes((30, 20, 10, 255, 60, 50, 40, 128))
        rgb = bytes((10, 20, 30, 40, 50, 60))
        want = bytes((10, 20, 30, 40, 50, 60))
        for fmt, raw in (("R8G8B8A8_UNORM", rgba), ("B8G8R8A8_UNORM", bgra), ("R8G8B8_UNORM", rgb)):
            with self.subTest(fmt=fmt):
                frame = pr.decode_screenshot(self._msg(2, 1, fmt, raw))
                self.assertEqual((frame.width, frame.height, frame.pixels), (2, 1, want))
        flipped = pr.decode_screenshot(self._msg(1, 2, "R8G8B8_UNORM", rgb, flipped=True))
        self.assertEqual(flipped.pixels, bytes((40, 50, 60, 10, 20, 30)))
        with self.assertRaisesRegex(pr.CaptureFailed, r"5 bytes.*2x1x3"):
            pr.decode_screenshot(self._msg(2, 1, "R8G8B8_UNORM", b"\x00" * 5))


if __name__ == "__main__":
    unittest.main()
