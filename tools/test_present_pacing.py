# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The player's present pacing, measured against a synthetic display.

``present_slot_due_at()`` in ``src/rt/gui.c`` is the player's present pacing rule: output slots
sit one cap period apart, a submission takes the nearest slot, and a second submission inside
one slot is dropped. It already takes the host clock as an argument, so the ``--pacing-bench``
mode of ``SR_GUI_PRESENT_SELFTEST`` drives it with a fake clock and a fake present, with no
window, GPU or wall clock.

Each case is one display that flips at a fixed rate, with every flip presented once. The bench
prints the update rate and the worst gap between updates, and this module holds the thresholds:
a steady display at or above the cap must keep the cap's rate without holding any frame longer
than one and a half cap periods, and a stall must not leave the pacer behind once it recovers.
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
NS_PER_MS = 1e6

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

    def assert_rate_is_the_cap(self, case: str, rate_field: str = "rate") -> None:
        cap = self.cases[case]["cap_hz"]
        got = self.cases[case][rate_field]
        self.assertAlmostEqual(got, cap, delta=0.05,
                               msg=f"{case}: {rate_field} {got} misses the cap {cap}")

    def assert_no_held_frame(self, case: str, periods: float) -> None:
        bound = periods * self.period_ms(case)
        got = self.cases[case]["worst_gap_ms"]
        self.assertLessEqual(got, bound,
                             msg=f"{case}: worst gap {got} ms exceeds {bound} ms")

    def test_steady_60_000_hz_display_keeps_the_cap_without_a_doubled_frame(self) -> None:
        case = "steady_60hz"
        self.assertGreaterEqual(self.cases[case]["rate"], 59.8)
        self.assertLessEqual(self.cases[case]["rate"], 60.05)
        self.assert_no_held_frame(case, 1.5)

    def test_steady_59_94_hz_display_presents_every_flip(self) -> None:
        case = "steady_59_94hz"
        self.assert_rate_is_the_cap(case)
        self.assertEqual(self.cases[case]["dropped"], 0)
        self.assert_no_held_frame(case, 1.5)

    def test_steady_144_hz_display_keeps_the_cap(self) -> None:
        case = "steady_144hz"
        self.assert_rate_is_the_cap(case)
        self.assert_no_held_frame(case, 1.5)

    def test_one_late_frame_catches_up_without_drift(self) -> None:
        case = "late_frame"
        self.assert_rate_is_the_cap(case, "rate_after_stall")
        self.assertGreaterEqual(self.cases[case]["stall_gap_ms"], 40.0)
        self.assertGreaterEqual(self.cases[case]["skipped"], 1.0)
        self.assertLessEqual(self.cases[case]["recovery_gap_ms"], self.period_ms(case) + 2.0)
        self.assert_no_held_frame(case, 1.5)

    def test_a_long_stall_recovers_without_a_burst(self) -> None:
        case = "long_stall"
        self.assert_rate_is_the_cap(case, "rate_after_stall")
        self.assertGreaterEqual(self.cases[case]["stall_gap_ms"], 500.0)
        self.assertGreaterEqual(self.cases[case]["skipped"], 10.0)
        self.assertLessEqual(self.cases[case]["recovery_gap_ms"], 2.0 * self.period_ms(case))
        self.assert_no_held_frame(case, 1.5)

    def test_one_millisecond_wakes_hold_the_cap(self) -> None:
        case = "wake_1ms"
        self.assert_rate_is_the_cap(case)
        self.assert_no_held_frame(case, 1.5)

    def test_fifteen_point_six_millisecond_wakes_hold_the_cap(self) -> None:
        case = "wake_15_6ms"
        self.assert_rate_is_the_cap(case)
        self.assert_no_held_frame(case, 2.0)


if __name__ == "__main__":
    unittest.main()
