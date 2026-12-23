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
"""

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
GUI_C = ROOT / "src" / "rt" / "gui.c"
QUICK_C = ROOT / "src" / "rt" / "overlay" / "overlay_quick.c"
SOURCES = ("src/rt/gui.c", "src/rt/ace.c", "src/core/nk_shared_helpers.c")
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


def _run_selftest(work: Path, lite: bool) -> subprocess.CompletedProcess:
    if CC is None:
        raise unittest.SkipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
    shim = work / "shim" / "SDL3"
    shim.mkdir(parents=True, exist_ok=True)
    (shim / "SDL_timer.h").write_text(SDL_TIMER_SHIM, encoding="ascii", newline="\n")
    (shim / "SDL_video.h").write_text("", encoding="ascii", newline="\n")
    exe = work / ("gui_present_lite.exe" if lite else "gui_present_default.exe")
    command = [CC, "-O0", "-fno-strict-aliasing", "-Wall", "-Wextra", f"-I{work / 'shim'}",
               "-Isrc/rt", "-Isrc/core", "-Isrc/ui", "-DSR_GUI_PRESENT_SELFTEST"]
    if lite:
        command.append("-DSR_LITE_PROFILE")
    command += ["-o", str(exe), *SOURCES, "-lm"]
    if sys.platform == "win32":
        command += ["-lgdi32", "-luser32"]
    build = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=300)
    if build.returncode != 0:
        raise AssertionError(f"the present selftest did not build:\n{build.stdout}{build.stderr}")
    return subprocess.run([str(exe)], cwd=work, capture_output=True, text=True, timeout=120)


def _function_body(source: str, name: str) -> str:
    match = re.search(r"^static \w+ " + re.escape(name) + r"\([^\n]*\) \{\n(.*?)^\}", source,
                      re.MULTILINE | re.DOTALL)
    if match is None:
        raise AssertionError(f"{name} is not defined in gui.c")
    return match.group(1)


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


if __name__ == "__main__":
    unittest.main()
