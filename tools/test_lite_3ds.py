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

    def test_submit_leaves_wait_to_the_next_buffer_write(self) -> None:
        assert CC is not None
        # Compile the real present control flow with an instrumented GSP and a
        # minimal pixel writer. The ARM scaler is tested separately.
        code = (ROOT / "src/platform/n3ds/lite_present.c").read_text(encoding="utf-8")
        def presenter_body(signature: str) -> str:
            start = code.index(signature)
            return code[start:code.index("\n}\n", start) + 3]

        implementation = "".join(presenter_body(signature) for signature in (
            "static void lite_complete_present(void)",
            "static void lite_poll_present(void)",
            "void gui_shutdown(void)",
            "static int lite_wait_for_display(void)",
            "static int lite_submit(",
            "int gui_present(",
        ))
        support = r"""#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define NK_LITE_SCREEN_BYTES 32
#define GSP_SCREEN_TOP 0
#define GFX_TOP 0
#define GSPGPU_EVENT_VBlank0 0
#define LITE_FAILURE 1
#define LITE_OS_QUIT 2
#define R_FAILED(x) ((x) < 0)
static int pending, waits, errors, writes_pending, queued, accepted, presented, s_quit, s_probe_frame;
static int s_display_hooked, s_display_hook, s_hid, s_immediate;
static int flush_failure, apt_open = 1, s_ready = 1, s_gfx = 1;
static int retired_while_pending;
static bool s_present_queued;
static uint8_t screen[NK_LITE_SCREEN_BYTES];
static uint8_t guest[16];
#define SR_HOST(address) (guest + (address))
static int gspIsPresentPending(int screen_id) { (void)screen_id; return pending; }
static int aptMainLoop(void) { return apt_open; }
static void gspWaitForVBlank(void) { ++waits; pending = 0; }
static void lite_quit(const char *msg, int code) { (void)msg; s_quit = s_immediate = code; ++errors; }
static void aptUnhook(int *hook) { (void)hook; }
static void gspSetEventCallback(int event, void (*fn)(void *), void *ctx, bool once) {
    (void)event; (void)fn; (void)ctx; (void)once;
}
static void gfxExit(void) { pending = 0; }
static void hidExit(void) {}
static int GSPGPU_FlushDataCache(uint8_t *data, unsigned size) {
    return data != screen || size != sizeof screen || flush_failure ? -1 : 0;
}
static void gfxScreenSwapBuffers(int screen_id, bool stereo) {
    (void)screen_id; (void)stereo;
    ++queued; pending = 1;
}
static uint64_t svcGetSystemTick(void) { return 7; }
static void nk_lite_display_waited(uint64_t ticks) { (void)ticks; }
static uint32_t nk_lite_frame_bytes(unsigned format, uint32_t stride) { (void)format; return stride; }
static int lite_display_readable(uint32_t addr, uint32_t bytes) { return addr == 0 && bytes == 4; }
static int lite_top_buffer(uint8_t **buffer) { *buffer = screen; return 1; }
static void lite_probe_accepted(const uint8_t *buf, uint32_t addr, int format, uint32_t stride) {
    (void)buf; (void)addr; (void)format; (void)stride; ++s_probe_frame;
}
static void nk_lite_frame_queued(uint64_t start, uint64_t end) {
    if (start == 7 && end == 7) ++accepted;
}
static void nk_lite_frame_retired(void) {
    if (pending) ++retired_while_pending;
    ++presented;
}
static int nk_lite_present_pixels(const uint8_t *src, uint32_t bytes, unsigned fmt,
        uint32_t stride, uint8_t *dst, unsigned cap, uint64_t start,
        int (*submit)(uint8_t *, uint64_t *), void (*record)(uint64_t, uint64_t)) {
    (void)fmt; (void)stride; (void)cap;
    if (pending) ++writes_pending;
    memcpy(dst,src,bytes);
    uint64_t end;
    if (!submit(dst,&end)) return 0;
    record(start,end);
    return 1;
}
"""
        exercise = r"""
int main(void) {
    if (!gui_present(0,3,4) || queued != 1 || accepted != 1 || presented != 0)
        return fprintf(stderr, "queued swap counted before GSP retirement\n"), 8;
    lite_poll_present();
    if (waits != 0 || !pending || presented != 0)
        return fprintf(stderr, "first swap blocked or was counted while pending\n"), 9;
    if (!gui_present(0,3,4) || queued != 2 || accepted != 2 || presented != 1 ||
        waits != 1 || writes_pending || retired_while_pending)
        return fprintf(stderr, "the next buffer write did not respect prior GSP retirement\n"), 10;
    pending = 0;
    lite_poll_present();
    lite_poll_present();
    if (presented != 2 || waits != 1)
        return fprintf(stderr, "a completed swap was dropped, counted twice, or waited on unnecessarily\n"), 11;
    flush_failure = 1;
    if (gui_present(0,3,4) || queued != 2 || accepted != 2 || presented != 2 || errors != 1)
        return fprintf(stderr, "flush failure advanced a frame\n"), 12;
    s_quit = s_immediate = flush_failure = 0;
    if (!gui_present(0,3,4) || queued != 3 || accepted != 3 || presented != 2)
        return fprintf(stderr, "third swap refused or counted before retirement\n"), 13;
    apt_open = 0;
    if (gui_present(0,3,4) || queued != 3 || accepted != 3 || presented != 2 ||
        waits != 1 || writes_pending || retired_while_pending || errors != 2)
        return fprintf(stderr, "APT cancellation advanced the pending frame\n"), 14;
    gui_shutdown();
    lite_poll_present();
    if (presented != 2 || waits != 1 || s_present_queued)
        return fprintf(stderr, "shutdown incorrectly counted or waited for an unconfirmed swap\n"), 15;
    apt_open = s_ready = s_gfx = 1;
    s_quit = s_immediate = 0;
    if (!gui_present(0,3,4) || accepted != 4 || presented != 2)
        return fprintf(stderr, "last swap refused or counted before retirement\n"), 16;
    pending = 0;
    gui_shutdown();
    if (accepted != 4 || presented != 3 || waits != 1 || retired_while_pending)
        return fprintf(stderr, "shutdown failed to record an observed final retirement\n"), 17;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / "present.c"
            exe = Path(scratch) / ("present.exe" if os.name == "nt" else "present")
            source.write_text(support + implementation + exercise, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(exe)],
                check=True,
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
    NkLiteFrameTotals totals = {0};
    uint64_t ticks = 40;
    uint32_t blanks = UINT32_MAX - 1u, suspend = 0;
    nk_lite_ge_enter(&stats, stdout, 0x08800004u, 0);
    nk_lite_ge_return(&stats, stdout, 1000, 0x08800008u, 2);
    for (unsigned frame = 1; frame <= 123; ++frame) {
        ticks += frame == 2 ? 30 : 10;
        blanks += frame < 6 ? frame - 1 : 2;
        suspend += frame == 6;
        totals.present_wait_ticks += 1;
        const NkLiteQueuedFrame queued = {3, stats.ge_calls_returned, stats.ge_total_ticks, totals};
        /* The next list can run before GSP confirms the previous swap. */
        if (frame < 123) {
            nk_lite_ge_enter(&stats, stdout, 0x08800000u + 4u * (frame + 1), 1);
            nk_lite_ge_return(&stats, stdout, 1000, 0x08800008u, 2);
        }
        nk_lite_log_present(&stats, stdout, 1000, ticks, blanks, suspend, &queued);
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
            "LITE_FRAME frames=60 window_frames=60 intervals=59 avg_ms=10.339 worst_ms=30.000"
            " ge_avg_ms=2.000 present_avg_ms=2.000 wait_avg_ms=1.000 guest_aot_ms=NOT_MEASURED"
            " vb0=0 vb1=1 vb2=55 vb3=1 vb_more=1 vb_suspend=1",
            "LITE_FRAME frames=120 window_frames=60 intervals=60 avg_ms=10.000 worst_ms=10.000"
            " ge_avg_ms=2.000 present_avg_ms=2.000 wait_avg_ms=1.000 guest_aot_ms=NOT_MEASURED"
            " vb0=0 vb1=0 vb2=60 vb3=0 vb_more=0 vb_suspend=0",
            "LITE_FRAME frames=123 window_frames=3 intervals=3 avg_ms=10.000 worst_ms=10.000"
            " ge_avg_ms=2.000 present_avg_ms=2.000 wait_avg_ms=1.000 guest_aot_ms=NOT_MEASURED"
            " vb0=0 vb1=0 vb2=3 vb3=0 vb_more=0 vb_suspend=0",
            "LITE_GE_SUMMARY calls_entered=125 calls_returned=124 first_addr=0x08800004 last_addr=0x08801004"
            " calls_returned_after_last_present=1 ge_ms_after_last_present=5.000",
        ])
