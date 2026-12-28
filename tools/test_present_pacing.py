# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The player's present pacing, measured against a synthetic producer.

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

The build is the sources of ``make gui-present-selftest`` against a small timer header, so the
suite also runs on a host with no SDL3.
"""

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
SOURCES = ("src/rt/gui.c", "src/rt/ace.c", "src/core/nk_shared_helpers.c")
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")

# The selftest includes <SDL3/SDL_video.h> but uses nothing from it, and reads SDL only for its
# monotonic clock.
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


def _build_and_run(work: Path) -> dict[str, dict[str, float]]:
    if CC is None:
        raise unittest.SkipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
    shim = work / "shim" / "SDL3"
    shim.mkdir(parents=True, exist_ok=True)
    (shim / "SDL_timer.h").write_text(SDL_TIMER_SHIM, encoding="ascii", newline="\n")
    (shim / "SDL_video.h").write_text("", encoding="ascii", newline="\n")
    exe = work / "present_pacing_bench.exe"
    command = [CC, "-O0", "-fno-strict-aliasing", "-Wall", "-Wextra", f"-I{work / 'shim'}",
               "-Isrc/rt", "-Isrc/core", "-Isrc/ui", "-DSR_GUI_PRESENT_SELFTEST",
               "-o", str(exe), *SOURCES, "-lm"]
    if sys.platform == "win32":
        command += ["-lgdi32", "-luser32"]
    build = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
    if build.returncode != 0:
        raise AssertionError(f"the present selftest did not build:\n{build.stdout}{build.stderr}")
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
        """No two presents share a slot: the closest pair is at least half a period apart."""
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
