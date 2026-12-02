# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The OpenGL presenter shows a frame exactly where the plan puts it (#3493, stage 1).

``src/rt/gpu_gl/gl_present.c`` uploads an RGBA8 frame and draws it into the default framebuffer
of the current OpenGL context at a destination rectangle given from the top-left. The harness
below opens an SDL offscreen window with a desktop OpenGL 3.3 core context and then an OpenGL
ES 3.0 context, presents a 480x272 frame whose every pixel is distinct (its colour encodes its
own column and row), reads the framebuffer back and compares every pixel:

- a 2x nearest rectangle inside a larger window, as integer scaling places it: each window pixel
  is the frame pixel it covers, and every pixel outside is black;
- a one-to-one linear rectangle at an odd offset: the frame's bytes exactly;
- a frame whose rows are padded, as a PSP framebuffer's stride pads them;
- an empty rectangle, which leaves the window black, and rectangles that leave the window,
  which are refused.

A host with no OpenGL context through SDL (no EGL or GL driver) skips with the reason; that is
not a pass.
"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
PRESENT_C = ROOT / "src" / "rt" / "gpu_gl" / "gl_present.c"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
PKG_CONFIG = shutil.which("pkg-config")
SKIP_STATUS = 77

HARNESS = r'''
#include "gpu_gl/gl_present.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SRC_W 480
#define SRC_H 272

/* Every pixel of the frame is distinct: red and green are the column and row's low bytes, blue
 * their high bits and a marker, so a flipped, shifted or mirrored picture differs somewhere. */
static void src_pixel(int x, int y, uint8_t out[3]) {
    out[0] = (uint8_t)(x & 0xFF);
    out[1] = (uint8_t)(y & 0xFF);
    out[2] = (uint8_t)(((x >> 8) & 3) | (((y >> 8) & 3) << 2) | 0xA0);
}

static void *load(const char *name) { return (void *)SDL_GL_GetProcAddress(name); }

static int s_fail;

static void check(int ok, const char *api, const char *what) {
    if (!ok) { printf("FAIL %s: %s\n", api, what); s_fail++; }
}

/* Presents the frame at `r` in a dw x dh window and compares every window pixel. */
static long present_case(const char *api, const char *label, SDL_Window *w, int dw, int dh,
                         const uint8_t *frame, size_t pitch, GlPresentRect r) {
    if (!SDL_SetWindowSize(w, dw, dh)) { check(0, api, "resize"); return -1; }
    SDL_SyncWindow(w);
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(w, &pw, &ph);
    if (pw != dw || ph != dh) { printf("FAIL %s: %s window is %dx%d, not %dx%d\n", api, label, pw, ph, dw, dh); s_fail++; return -1; }
    if (!gl_present_frame(frame, SRC_W, SRC_H, pitch, &r, dw, dh)) { check(0, api, label); return -1; }
    uint8_t *got = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4u);
    if (!got || !gl_present_read(got, dw, dh)) { check(0, api, "read back"); free(got); return -1; }
    long bad = 0;
    for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) {
        uint8_t want[3] = { 0, 0, 0 };
        if (r.w > 0 && r.h > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
            int sx = (int)((long long)(x - r.x) * SRC_W / r.w), sy = (int)((long long)(y - r.y) * SRC_H / r.h);
            src_pixel(sx, sy, want);
        }
        const uint8_t *g = got + ((size_t)y * (size_t)dw + (size_t)x) * 4u;
        if (g[0] != want[0] || g[1] != want[1] || g[2] != want[2]) {
            if (bad < 3) printf("DIFF %s %s at (%d,%d): got %u,%u,%u want %u,%u,%u\n", api, label, x, y,
                                g[0], g[1], g[2], want[0], want[1], want[2]);
            bad++;
        }
    }
    free(got);
    printf("CASE %s %s pixels=%ld mismatches=%ld\n", api, label, (long)dw * dh, bad);
    if (bad) s_fail++;
    return bad;
}

static int run_api(const char *api, GlPresentApi which) {
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                        which == GL_PRESENT_ES_30 ? SDL_GL_CONTEXT_PROFILE_ES : SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, which == GL_PRESENT_ES_30 ? 0 : 3);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_Window *w = SDL_CreateWindow("gl-present", 1000, 600, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!w) { printf("NOCONTEXT %s: window: %s\n", api, SDL_GetError()); return 0; }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) { printf("NOCONTEXT %s: context: %s\n", api, SDL_GetError()); SDL_DestroyWindow(w); return 0; }
    char why[256] = "";
    if (!gl_present_init(which, load, why, sizeof why)) {
        printf("FAIL %s: init: %s\n", api, why);
        s_fail++;
    } else {
        printf("API %s version=[%s] renderer=[%s]\n", api, gl_present_version(), gl_present_renderer());
        const size_t pitch = SRC_W * 4u, padded = 512u * 4u;
        uint8_t *frame = (uint8_t *)calloc(SRC_H, padded);
        uint8_t *packed = (uint8_t *)calloc(SRC_H, pitch);
        for (int y = 0; y < SRC_H; y++) for (int x = 0; x < SRC_W; x++) {
            uint8_t p[3]; src_pixel(x, y, p);
            memcpy(packed + (size_t)y * pitch + (size_t)x * 4u, p, 3); packed[(size_t)y * pitch + (size_t)x * 4u + 3] = 255;
            memcpy(frame + (size_t)y * padded + (size_t)x * 4u, p, 3); frame[(size_t)y * padded + (size_t)x * 4u + 3] = 255;
        }
        /* The columns past 480 in a padded row are not the frame's; they must never show. */
        for (int y = 0; y < SRC_H; y++) memset(frame + (size_t)y * padded + pitch, 0xEE, padded - pitch);
        present_case(api, "nearest-2x", w, 1000, 600, packed, pitch, (GlPresentRect){ 20, 28, 960, 544, 1 });
        present_case(api, "linear-1x-odd-offset", w, 507, 290, packed, pitch, (GlPresentRect){ 13, 7, 480, 272, 0 });
        present_case(api, "padded-rows", w, 480, 272, frame, padded, (GlPresentRect){ 0, 0, 480, 272, 1 });
        present_case(api, "empty-rect", w, 480, 272, packed, pitch, (GlPresentRect){ 0, 0, 0, 0, 1 });
        GlPresentRect outside = { 30, 0, 480, 272, 1 };
        check(!gl_present_frame(packed, SRC_W, SRC_H, pitch, &outside, 480, 272), api, "a rectangle past the right edge is refused");
        GlPresentRect negative = { -1, 0, 100, 100, 1 };
        check(!gl_present_frame(packed, SRC_W, SRC_H, pitch, &negative, 480, 272), api, "a negative origin is refused");
        check(!gl_present_frame(packed, SRC_W, SRC_H, SRC_W * 4u - 4u, &negative, 480, 272), api, "a short pitch is refused");
        printf("REFUSED %s 3\n", api);
        free(frame); free(packed);
    }
    gl_present_shutdown();
    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(w);
    return 1;
}

int main(void) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (!SDL_Init(SDL_INIT_VIDEO)) { printf("NOCONTEXT sdl: %s\n", SDL_GetError()); return 77; }
    int ran = run_api("desktop-gl-3.3-core", GL_PRESENT_DESKTOP_33);
    ran += run_api("gles-3.0", GL_PRESENT_ES_30);
    SDL_Quit();
    if (!ran) return 77;
    return s_fail ? 1 : 0;
}
'''


def _sdl3_flags() -> list[str] | None:
    if not PKG_CONFIG:
        return None
    probe = subprocess.run([PKG_CONFIG, "--cflags", "--libs", "sdl3"], capture_output=True, text=True)
    return probe.stdout.split() if probe.returncode == 0 else None


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class GlPresentTests(unittest.TestCase):
    output = ""
    returncode = -1

    @classmethod
    def setUpClass(cls) -> None:
        assert CC is not None
        flags = _sdl3_flags()
        if flags is None:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: no SDL3 development package (pkg-config sdl3)")
        with tempfile.TemporaryDirectory(prefix="nk-gl-present-") as tmp:
            harness = Path(tmp) / "gl_present_harness.c"
            harness.write_text(HARNESS, encoding="utf-8")
            exe = Path(tmp) / "gl_present_harness.exe"
            build = subprocess.run(
                [CC, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'src' / 'rt'}", "-o",
                 str(exe), str(harness), str(PRESENT_C), *flags],
                capture_output=True, text=True, timeout=300,
            )
            if build.returncode != 0:
                raise AssertionError(f"harness did not build:\n{build.stdout}{build.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
        cls.output = run.stdout + run.stderr
        if run.returncode == SKIP_STATUS:
            raise unittest.SkipTest(f"TOOLCHAIN_MISSING: no OpenGL context through SDL3 ({cls.output.strip()})")
        cls.returncode = run.returncode

    def test_every_presented_pixel_is_the_frame_pixel_it_covers(self) -> None:
        self.assertEqual(self.returncode, 0, self.output)
        cases = re.findall(r"^CASE (\S+) (\S+) pixels=(\d+) mismatches=(\d+)$", self.output, re.MULTILINE)
        apis = {api for api, _label, _pixels, _bad in cases}
        self.assertTrue(apis, self.output)
        labels = {"nearest-2x", "linear-1x-odd-offset", "padded-rows", "empty-rect"}
        for api in apis:
            with self.subTest(api=api):
                self.assertEqual({label for a, label, _p, _b in cases if a == api}, labels)
        for api, label, pixels, bad in cases:
            with self.subTest(api=api, case=label):
                self.assertGreater(int(pixels), 0)
                self.assertEqual(int(bad), 0)

    def test_both_apis_ran_when_the_host_offers_them(self) -> None:
        ran = set(re.findall(r"^API (\S+) ", self.output, re.MULTILINE))
        missing = set(re.findall(r"^NOCONTEXT (\S+):", self.output, re.MULTILINE))
        self.assertEqual(ran | missing, {"desktop-gl-3.3-core", "gles-3.0"}, self.output)
        self.assertTrue(ran, self.output)

    def test_rectangles_outside_the_window_are_refused(self) -> None:
        for api in re.findall(r"^API (\S+) ", self.output, re.MULTILINE):
            with self.subTest(api=api):
                self.assertIn(f"REFUSED {api} 3", self.output)
        self.assertNotIn("FAIL ", self.output)


if __name__ == "__main__":
    unittest.main()
