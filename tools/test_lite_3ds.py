# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Exercise the portable parts of the New 3DS presenter and its device log."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = shutil.which("gcc")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: C compiler unavailable")
class LiteHostTests(unittest.TestCase):
    def test_frame_scaler_and_pad(self) -> None:
        assert CC is not None
        with tempfile.TemporaryDirectory() as scratch:
            exe = Path(scratch) / ("frame.exe" if os.name == "nt" else "frame")
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 str(ROOT / "tests/native/lite_frame_selftest.c"), "-o", str(exe)], check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_only_completed_frame_intervals_are_averaged(self) -> None:
        assert CC is not None
        harness = """\
#include "lite_log.h"
#include <string.h>

int main(void) {
    NkLiteExit exit_state = {0};
    nk_lite_remember_exit(&exit_state, "LITE_START_SELECT_EXIT", 0);
    nk_lite_remember_exit(&exit_state, "sceKernelExitGame", 0);
    if (strcmp(exit_state.reason, "LITE_START_SELECT_EXIT") || nk_lite_status(&exit_state, 0)) return 1;
    nk_lite_remember_exit(&exit_state, "unregistered_nid", 1);
    nk_lite_remember_exit(&exit_state, "driver_refusal", 1);
    if (strcmp(exit_state.reason, "unregistered_nid") || !nk_lite_status(&exit_state, 0) ||
        nk_lite_status(&exit_state, 7) != 7) return 2;
    NkLiteFrameLog stats = {0};
    uint64_t ticks = 40;
    for (unsigned frame = 1; frame <= 123; ++frame) {
        ticks += frame == 2 ? 30 : 10;
        nk_lite_ge_enter(&stats, stdout, 0x08800000u + 4u * frame, frame > 1);
        nk_lite_ge_return(&stats, stdout, 1000, 0x08800008u, 2);
        nk_lite_log_present(&stats, stdout, 1000, ticks - 3, ticks);
    }
    nk_lite_ge_enter(&stats, stdout, 0x08801000u, 0);
    nk_lite_ge_return(&stats, stdout, 1000, 0x08801004u, 5);
    nk_lite_ge_enter(&stats, stdout, 0x08801004u, 1);
    nk_lite_log_tail(&stats, stdout, 1000);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            src = Path(scratch) / "timing.c"
            exe = Path(scratch) / ("timing.exe" if os.name == "nt" else "timing")
            src.write_text(harness, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I",
                 str(ROOT / "src/platform/n3ds"), str(src), "-o", str(exe)], check=True,
            )
            lines = subprocess.check_output([str(exe)], text=True).splitlines()
        self.assertEqual(lines, [
            "LITE_GE_FIRST_ENTER addr=0x08800004 resume=0",
            "LITE_GE_FIRST_RETURN next=0x08800008 ge_ms=2.000",
            "LITE_FIRST_PRESENT frames=1 ge_calls=1 ge_ms=2.000 present_ms=3.000",
            "LITE_FRAME frames=60 intervals=59 avg_ms=10.339 worst_ms=30.000"
            " ge_avg_ms=2.000 present_avg_ms=3.000 guest_aot_ms=NOT_MEASURED",
            "LITE_FRAME frames=120 intervals=60 avg_ms=10.000 worst_ms=10.000"
            " ge_avg_ms=2.000 present_avg_ms=3.000 guest_aot_ms=NOT_MEASURED",
            "LITE_FRAME_TAIL frames=123 window_frames=3 intervals=3 interval_ms=30.000 worst_ms=10.000"
            " ge_calls=3 ge_ms=6.000 present_ms=9.000",
            "LITE_GE_SUMMARY calls_entered=125 calls_returned=124 first_addr=0x08800004 last_addr=0x08801004"
            " calls_returned_after_last_present=1 ge_ms_after_last_present=5.000",
        ])
