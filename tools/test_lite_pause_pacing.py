# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""A Lite build's pause menu keeps the frame pacing its profile fixes (#3492).

A one-game Lite build (``SR_LITE_PROFILE``) fixes its settings at build time, the output cap
among them (``SR_FPS_CAP=native``). The pause menu's Frame pacing row (#2002) would undo that:
its "No extra cap" choice sets the cap to 0 for the rest of the run. ``src/rt/gui.c`` fills the
row from ``pause_pacing_row`` and applies a choice in ``pause_display_act``. In a Lite build the
first offers no row, and the second changes nothing and says so.

The harness builds the host present selftest (the sources of ``make gui-present-selftest`` with
``SR_GUI_PRESENT_SELFTEST``) twice, as a default build and as a Lite build, and runs each. The
selftest's own assertions check the rows and the cap. This test checks what each build says when
a pacing choice reaches it, and that the menu and the cap have no other route. The selftest reads
SDL only for its monotonic clock, so it is built against a small timer header. That lets the
hosted Python job, which has no SDL3, run it.

The second class measures the player's present pacing against a synthetic producer.

``present_slot_due_at()`` in ``src/rt/gui.c`` decides which presented frame reaches the display:
output slots sit one cap period apart, a submission takes the nearest slot, and a second
submission inside one slot is dropped. It already takes the host clock as an argument, so the
``--pacing-bench`` mode of ``SR_GUI_PRESENT_SELFTEST`` drives it with a fake clock and a fake
present, with no window, GPU or wall clock.

The cases are producers, not displays, and the cap they meet is the PSP's 59.94 Hz: the game
presents on its own VBLANK, and a faster display repeats a frame. An Enhanced or Ace run that
follows a screen near 60 Hz takes that screen's rate for the cap and the limiter alike (#5856);
that rate is not measured here.
A producer at or under the cap must present every frame; a faster producer must be held to the
cap without a burst. A stall may hold one frame, and the recovery gap says whether the rule
came back at once. The scheduler's own frame limiter (``vblank_pace`` in ``src/rt/sched.c``)
paces the guest, to 59.94 Hz unless it follows such a screen, and is measured by the scheduler
selftest, not here.
"""

from pathlib import Path
from platform import machine
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
GUI_C = ROOT / "src" / "rt" / "gui.c"
QUICK_C = ROOT / "src" / "rt" / "overlay" / "overlay_quick.c"
SOURCES = ("src/rt/gui.c", "src/rt/sr_coro.c", "src/rt/ace.c", "src/core/nk_shared_helpers.c")
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")

# The selftest's clock. The selftest includes <SDL3/SDL_video.h> but uses nothing from it.
SDL_TIMER_SHIM = """\
#ifndef NK_TEST_SDL_TIMER_SHIM_H
#define NK_TEST_SDL_TIMER_SHIM_H
#include <stdint.h>
#include <time.h>
static inline uint64_t SDL_GetTicksNS(void) {
    struct timespec ts;
#ifdef _WIN32
    timespec_get(&ts, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#endif
"""

FIXED_LINE = "SR_PAUSE: frame pacing is fixed in this build; the choice changes nothing"
UNCAPPED_LINE = "SR_PAUSE: frame pacing no extra cap"


def build_present_selftest(work: Path, exe: Path, *defines: str) -> None:
    """Build SR_GUI_PRESENT_SELFTEST as `make gui-present-selftest` does, with no SDL3 needed."""
    if CC is None:
        raise unittest.SkipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
    shim = work / "shim" / "SDL3"
    shim.mkdir(parents=True, exist_ok=True)
    (shim / "SDL_timer.h").write_text(SDL_TIMER_SHIM, encoding="ascii", newline="\n")
    (shim / "SDL_video.h").write_text("", encoding="ascii", newline="\n")
    command = [CC, "-O0", "-fno-strict-aliasing", "-Wall", "-Wextra", f"-I{work / 'shim'}",
               "-Isrc/rt", "-Isrc/core", "-Isrc/ui", "-DSR_GUI_PRESENT_SELFTEST", *defines]
    # Match gui-present-selftest. Unused window callbacks depend on the game runtime.
    command += ["-ffunction-sections", "-fdata-sections",
                "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"]
    command += ["-o", str(exe), *SOURCES, "-lm"]
    if sys.platform == "win32":
        command += ["-lgdi32", "-luser32"]
    build = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
    if build.returncode != 0:
        raise AssertionError(f"the present selftest did not build:\n{build.stdout}{build.stderr}")


def _run_selftest(work: Path, lite: bool) -> subprocess.CompletedProcess:
    exe = work / ("gui_present_lite.exe" if lite else "gui_present_default.exe")
    build_present_selftest(work, exe, *(["-DSR_LITE_PROFILE"] if lite else []))
    return subprocess.run([str(exe)], cwd=work, capture_output=True, text=True, timeout=120)


def _function_body(source: str, name: str) -> str:
    match = re.search(r"^static \w+ " + re.escape(name) + r"\([^\n]*\) \{\n(.*?)^\}", source,
                      re.MULTILINE | re.DOTALL)
    if match is None:
        raise AssertionError(f"{name} is not defined in gui.c")
    return match.group(1)


class DialogStackTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform.startswith("linux") and machine() in ("x86_64", "aarch64"),
                         "needs a Linux host with the Android stack switch")
    def test_guest_dialog_uses_the_android_stack_switch(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-dialog-stack-") as tmp:
            exe = Path(tmp) / "dialog"
            build_present_selftest(Path(tmp), exe, "-DSR_CORO_BACKEND_ASM")
            run = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class LitePausePacingTests(unittest.TestCase):
    default: subprocess.CompletedProcess
    lite: subprocess.CompletedProcess

    @classmethod
    def setUpClass(cls) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-lite-pause-") as tmp:
            cls.default = _run_selftest(Path(tmp), lite=False)
            cls.lite = _run_selftest(Path(tmp), lite=True)

    def test_a_default_build_keeps_the_frame_pacing_row(self) -> None:
        self.assertEqual(self.default.returncode, 0, self.default.stdout + self.default.stderr)
        self.assertIn(UNCAPPED_LINE, self.default.stderr)
        self.assertNotIn(FIXED_LINE, self.default.stderr)

    def test_a_lite_build_offers_no_row_and_keeps_the_cap(self) -> None:
        """The selftest's Lite case sends every pacing value from -1 to the row's count."""
        self.assertEqual(self.lite.returncode, 0, self.lite.stdout + self.lite.stderr)
        self.assertEqual(self.lite.stderr.count(FIXED_LINE), 4, self.lite.stderr)
        self.assertNotIn(UNCAPPED_LINE, self.lite.stderr)

    def test_the_menu_and_the_cap_have_no_other_route(self) -> None:
        """The pause model takes its row from pause_pacing_row, the page draws the row only when
        the model has one, and outside the selftest only pause_display_act changes the cap."""
        gui = GUI_C.read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"model\.pacing = [^;]*;", gui),
                         ["model.pacing = pause_pacing_row(present_cap());"])
        self.assertIn("if (model->pacing > 0) {", QUICK_C.read_text(encoding="utf-8"))
        runtime = gui.split("#undef NDEBUG", 1)[0]
        self.assertEqual(runtime.count("present_set_cap("), 2)  # its definition and one call
        act = _function_body(gui, "pause_display_act")
        self.assertIn("present_set_cap(", act)
        fixed = act.index("if (PAUSE_PACING_FIXED)")
        self.assertLess(fixed, act.index("present_set_cap("))
        self.assertIn("if (PAUSE_PACING_FIXED) return 0;", _function_body(gui, "pause_pacing_row"))
        self.assertRegex(gui, r"#ifdef SR_LITE_PROFILE\n#define PAUSE_PACING_FIXED 1\n#else\n"
                              r"#define PAUSE_PACING_FIXED 0\n#endif")

    def test_a_marked_problem_has_no_other_route(self) -> None:
        """#3404: the selftest runs pause_mark_act. The menu's action goes through it to the run log,
        and the page says "marked" from nothing else."""
        runtime = GUI_C.read_text(encoding="utf-8").split("#undef NDEBUG", 1)[0]
        self.assertRegex(_function_body(runtime, "gui_pause_act"),
                         r"case NK_OVERLAY_ACT_MARK_PROBLEM:\s*"
                         r"\(void\)pause_mark_act\(action, stderr, sr_display_vcount\(\)\);")
        self.assertEqual(re.findall(r"s_pause_mark_written = [^;]*;", runtime),
                         ["s_pause_mark_written = pause_mark_write(log, action.value, vblank);"])
        self.assertEqual(re.findall(r"model\.mark_written = [^;]*;", runtime),
                         ["model.mark_written = s_pause_mark_written != 0;"])


def _build_and_run(work: Path) -> dict[str, dict[str, float]]:
    exe = work / "present_pacing_bench.exe"
    build_present_selftest(work, exe)
    run = subprocess.run([str(exe), "--pacing-bench"], cwd=work, capture_output=True,
                         text=True, timeout=120)
    if run.returncode != 0:
        raise AssertionError(f"the pacing bench failed:\n{run.stdout}{run.stderr}")
    return _measurements(run.stdout)


def _measurements(stdout: str) -> dict[str, dict[str, float]]:
    cases: dict[str, dict[str, float]] = {}
    for line in stdout.splitlines():
        if not line.startswith("PACING_BENCH "):
            continue
        fields = line.split()[1:]
        case = fields[0].split("=", 1)[1]
        cases[case] = {name: float(value) for name, value in
                       (field.split("=", 1) for field in fields[1:])}
    if not cases:
        raise AssertionError(f"the pacing bench printed no measurements:\n{stdout}")
    return cases


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class PresentPacingTests(unittest.TestCase):
    cases: dict[str, dict[str, float]]

    @classmethod
    def setUpClass(cls) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-present-pacing-") as tmp:
            cls.cases = _build_and_run(Path(tmp))

    def period_ms(self, case: str) -> float:
        """One cap period, in milliseconds, as the bench measured the cap."""
        return 1000.0 / self.cases[case]["cap_hz"]

    def assert_rate_is_the_cap(self, case: str, field: str = "rate") -> None:
        cap = self.cases[case]["cap_hz"]
        got = self.cases[case][field]
        self.assertAlmostEqual(got, cap, delta=0.05,
                               msg=f"{case}: {field} {got} misses the cap {cap}")

    def assert_no_burst(self, case: str, field: str = "min_gap_ms") -> None:
        """In this case the closest two presents are at least half a period apart (no general rule)."""
        got = self.cases[case][field]
        bound = self.period_ms(case) / 2.0
        self.assertGreaterEqual(got, bound, msg=f"{case}: {field} {got} ms is under {bound} ms")

    def assert_worst_gap(self, case: str, bound_ms: float) -> None:
        got = self.cases[case]["worst_gap_ms"]
        self.assertLessEqual(got, bound_ms, msg=f"{case}: worst gap {got} ms exceeds {bound_ms} ms")

    def test_a_59_94_hz_producer_presents_every_flip(self) -> None:
        case = "producer_59_94hz"
        self.assert_rate_is_the_cap(case)
        self.assertEqual(self.cases[case]["dropped"], 0)
        self.assertEqual(self.cases[case]["skipped"], 0)
        self.assert_no_burst(case)
        self.assert_worst_gap(case, self.period_ms(case) + 1.0)

    def test_a_60_000_hz_producer_is_held_to_the_cap(self) -> None:
        """0.06 Hz faster than the cap: the cap drops the one flip in 1001 it must."""
        case = "producer_60hz"
        self.assert_rate_is_the_cap(case)
        self.assertGreaterEqual(self.cases[case]["dropped"], 1)
        self.assertEqual(self.cases[case]["skipped"], 0)
        self.assert_no_burst(case)
        self.assert_worst_gap(case, 2.0 * self.period_ms(case) + 1.0)

    def test_a_144_hz_producer_is_held_to_the_cap(self) -> None:
        case = "producer_144hz"
        self.assert_rate_is_the_cap(case)
        self.assertGreaterEqual(self.cases[case]["dropped"], 1)
        self.assert_no_burst(case)
        self.assert_worst_gap(case, 2.0 * self.period_ms(case) + 1.0)

    def test_one_late_frame_returns_to_the_grid(self) -> None:
        """The grid keeps its phase over one late frame, and the producer is back on its own
        times, so the next gap is short."""
        case = "late_frame"
        self.assert_rate_is_the_cap(case, "rate_after_stall")
        self.assertGreaterEqual(self.cases[case]["stall_gap_ms"], 40.0)
        self.assertGreaterEqual(self.cases[case]["skipped"], 1.0)
        self.assertGreater(self.cases[case]["recovery_gap_ms"], 0.0)
        self.assertLess(self.cases[case]["recovery_gap_ms"], self.period_ms(case))
        self.assert_no_burst(case, "min_gap_after_stall_ms")
        self.assert_worst_gap(case, self.period_ms(case) + 1.0)

    def test_a_long_stall_recovers_without_a_burst(self) -> None:
        case = "long_stall"
        self.assert_rate_is_the_cap(case, "rate_after_stall")
        self.assertGreaterEqual(self.cases[case]["stall_gap_ms"], 500.0)
        self.assertGreaterEqual(self.cases[case]["skipped"], 10.0)
        self.assertLessEqual(self.cases[case]["recovery_gap_ms"], 2.0 * self.period_ms(case))
        self.assert_no_burst(case, "min_gap_after_stall_ms")
        self.assert_worst_gap(case, self.period_ms(case) + 1.0)

    def test_a_stall_with_a_144_hz_producer_recovers_without_a_burst(self) -> None:
        """A producer faster than the cap would fill every slot of a backlog."""
        for case, stall_ms in (("late_frame_144hz", 40.0), ("long_stall_144hz", 500.0)):
            with self.subTest(case=case):
                self.assert_rate_is_the_cap(case, "rate_after_stall")
                self.assertGreaterEqual(self.cases[case]["stall_gap_ms"], stall_ms)
                self.assertGreaterEqual(self.cases[case]["skipped"], 1.0)
                self.assertLessEqual(self.cases[case]["recovery_gap_ms"],
                                     2.0 * self.period_ms(case))
                self.assert_no_burst(case, "min_gap_after_stall_ms")

    def test_one_millisecond_wakes_hold_the_cap(self) -> None:
        case = "wake_1ms"
        self.assert_rate_is_the_cap(case)
        self.assertEqual(self.cases[case]["skipped"], 0)
        self.assert_worst_gap(case, self.period_ms(case) + 1.0 + 0.5)

    def test_fifteen_point_six_millisecond_wakes_hold_the_cap(self) -> None:
        """A host timer one tick late costs one long frame, never the rate."""
        case = "wake_15_6ms"
        self.assert_rate_is_the_cap(case)
        self.assertEqual(self.cases[case]["skipped"], 0)
        self.assert_worst_gap(case, self.period_ms(case) + 15.6 + 0.5)


if __name__ == "__main__":
    unittest.main()
