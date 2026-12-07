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
- a second frame of the same size whose every pixel differs from the first: it shows whole, so
  a presenter that keeps an earlier frame, or refreshes only part of it, fails;
- an empty rectangle, which leaves the window black;
- a 2x rectangle filling the window, after the harness left the state another user of the
  context might: blending to zero, depth and stencil tests that nothing passes, a one-pixel scissor
  box, both faces culled, colour writes masked, rasterizer discard on, a linear sampler object on
  unit 0, pixel pack and unpack buffers bound, pack and unpack skips.

Before the presenter is set up for those, init is refused with its reason, and holds nothing of the good
init before it, for the other API than the context's, a context reporting version 2.1, a loader
missing one function, no loader, and no current context. After it, a rectangle past the window,
a negative origin, and a pitch shorter than a row or not a multiple of 4 (each with otherwise
valid arguments) are refused.

A host with no C compiler skips with a `TOOLCHAIN_MISSING:` reason. A host with no pkg-config, no
SDL3 development package or no OpenGL context through SDL (no EGL or GL driver) skips with a reason
that names what is missing and carries no prefix. The hosted Python shards have gcc but lack SDL3
and OpenGL support. The native GPU job sets `NK_GL_PRESENT_LOG=1` to print the harness output and
requires both APIs on llvmpipe with no skips.
"""

import os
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
GL_APIS = frozenset({"desktop-gl-3.3-core", "gles-3.0"})

HARNESS = r'''
#include "gpu_gl/gl_present.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SRC_W 480
#define SRC_H 272

/* GL entry points use __stdcall on 32-bit x86 Windows (gl_present.c's GLP_APIENTRY). */
#if defined(_WIN32) && !defined(_WIN64)
#define HOST_APIENTRY __stdcall
#else
#define HOST_APIENTRY
#endif

/* Every pixel of a frame is distinct: red and green are the column and row's low bytes, blue
 * their high bits and a marker, so a flipped, shifted or mirrored picture differs somewhere. A
 * frame with another salt XORs every channel with it, so each of its pixels differs. */
static void src_pixel(int x, int y, uint8_t salt, uint8_t out[3]) {
    out[0] = (uint8_t)((x & 0xFF) ^ salt);
    out[1] = (uint8_t)((y & 0xFF) ^ salt);
    out[2] = (uint8_t)((((x >> 8) & 3) | (((y >> 8) & 3) << 2) | 0xA0) ^ salt);
}

/* A frame of `salt` whose rows are `pitch` bytes apart. The bytes past each row and the four rows
 * past the last are 0xEE: not the frame's, so they must never show. */
static uint8_t *make_frame(uint8_t salt, size_t pitch) {
    const size_t size = ((size_t)SRC_H + 4u) * pitch;
    uint8_t *f = (uint8_t *)malloc(size);
    if (!f) return NULL;
    memset(f, 0xEE, size);
    for (int y = 0; y < SRC_H; y++) for (int x = 0; x < SRC_W; x++) {
        uint8_t *p = f + (size_t)y * pitch + (size_t)x * 4u;
        src_pixel(x, y, salt, p);
        p[3] = 255;
    }
    return f;
}

static void *load(const char *name) { return (void *)SDL_GL_GetProcAddress(name); }

/* The loader of a driver without one function. */
static const char *s_missing = "";
static void *load_missing_one(const char *name) { return strcmp(name, s_missing) == 0 ? NULL : load(name); }

/* The loader of a driver that reports OpenGL (ES) 2.1, older than either API the presenter asks
 * for: its glGetIntegerv answers GL_MAJOR_VERSION 2 and GL_MINOR_VERSION 1. */
typedef void (HOST_APIENTRY *HostGetIntegerv)(unsigned int pname, int *data);
static HostGetIntegerv s_real_get_integerv;
static void HOST_APIENTRY old_get_integerv(unsigned int pname, int *data) {
    s_real_get_integerv(pname, data);
    if (pname == 0x821Bu /* MAJOR_VERSION */) *data = 2;
    else if (pname == 0x821Cu /* MINOR_VERSION */) *data = 1;
}
static void *load_old(const char *name) {
    if (strcmp(name, "glGetIntegerv") != 0) return load(name);
    s_real_get_integerv = (HostGetIntegerv)load(name);
    return s_real_get_integerv ? (void *)old_get_integerv : NULL;
}

static int s_fail;

static void check(int ok, const char *api, const char *what) {
    if (!ok) { printf("FAIL %s: %s\n", api, what); s_fail++; }
}

/* An init that must be refused: it returned 0 with a reason naming `want`, and afterwards the
 * presenter holds nothing (no frame accepted, no version or renderer kept). */
static void init_refused(const char *api, const char *label, int ok, const char *why, const char *want,
                         const uint8_t *frame) {
    if (ok) { printf("FAIL %s: init %s was accepted\n", api, label); s_fail++; return; }
    const GlPresentRect r = { 0, 0, SRC_W, SRC_H, 1 };
    const int held = gl_present_frame(frame, SRC_W, SRC_H, SRC_W * 4u, &r, SRC_W, SRC_H) ||
                     gl_present_version()[0] != '\0' || gl_present_renderer()[0] != '\0';
    if (!strstr(why, want) || held) {
        printf("FAIL %s: init %s holds %d after the refusal, reason [%s] should name [%s]\n", api, label,
               held, why, want);
        s_fail++;
        return;
    }
    printf("INITREFUSED %s %s: %s\n", api, label, why);
}

/* A good init, then the init that must be refused: "holds nothing" then means the refusal dropped
 * what the good init built. */
static void refuse_after_good(const char *api, GlPresentApi which, const char *label, GlPresentApi asked,
                              GlPresentLoader loader, const char *want, const uint8_t *frame) {
    char why[256] = "";
    if (!gl_present_init(which, load, why, sizeof why)) {
        printf("FAIL %s: init before %s: %s\n", api, label, why);
        s_fail++;
        return;
    }
    why[0] = '\0';
    const int ok = gl_present_init(asked, loader, why, sizeof why);
    init_refused(api, label, ok, why, want, frame);
}

typedef void (HOST_APIENTRY *HostEnumFn)(unsigned int value);
typedef void (HOST_APIENTRY *HostTwoEnums)(unsigned int a, unsigned int b);
typedef void (HOST_APIENTRY *HostScissor)(int x, int y, int w, int h);
typedef void (HOST_APIENTRY *HostColorMask)(unsigned char r, unsigned char g, unsigned char b, unsigned char a);
typedef void (HOST_APIENTRY *HostStencilFunc)(unsigned int func, int ref, unsigned int mask);
typedef void (HOST_APIENTRY *HostPixelStorei)(unsigned int pname, int param);
typedef void (HOST_APIENTRY *HostGenNames)(int n, unsigned int *names);
typedef void (HOST_APIENTRY *HostBindSampler)(unsigned int unit, unsigned int sampler);
typedef void (HOST_APIENTRY *HostSamplerParameteri)(unsigned int sampler, unsigned int pname, int param);
typedef unsigned int (HOST_APIENTRY *HostGetError)(void);

/* Leaves the state another user of the context might, with the values OpenGL 3.3 core and OpenGL
 * ES 3.0 share. Each item the presenter kept would drop or change pixels of the next present or
 * read: blending to zero, a depth test and a stencil test no fragment passes, a one-pixel scissor
 * box, both faces culled, no colour channel written, primitives and clears discarded, a linear
 * sampler on unit 0, buffers with no storage bound for pixel unpack and pack, and nonzero skips
 * with a wider pack row (present_case reads into room for them). Returns 0 when it cannot. */
static int leave_foreign_state(const char *api, int desktop, int pack_row) {
    HostEnumFn enable = (HostEnumFn)SDL_GL_GetProcAddress("glEnable");
    HostEnumFn depth_func = (HostEnumFn)SDL_GL_GetProcAddress("glDepthFunc");
    HostEnumFn cull_face = (HostEnumFn)SDL_GL_GetProcAddress("glCullFace");
    HostTwoEnums blend_func = (HostTwoEnums)SDL_GL_GetProcAddress("glBlendFunc");
    HostTwoEnums bind_buffer = (HostTwoEnums)SDL_GL_GetProcAddress("glBindBuffer");
    HostScissor scissor = (HostScissor)SDL_GL_GetProcAddress("glScissor");
    HostColorMask color_mask = (HostColorMask)SDL_GL_GetProcAddress("glColorMask");
    HostStencilFunc stencil_func = (HostStencilFunc)SDL_GL_GetProcAddress("glStencilFunc");
    HostPixelStorei pixel_store = (HostPixelStorei)SDL_GL_GetProcAddress("glPixelStorei");
    HostGenNames gen_buffers = (HostGenNames)SDL_GL_GetProcAddress("glGenBuffers");
    HostGenNames gen_samplers = (HostGenNames)SDL_GL_GetProcAddress("glGenSamplers");
    HostBindSampler bind_sampler = (HostBindSampler)SDL_GL_GetProcAddress("glBindSampler");
    HostSamplerParameteri sampler_param = (HostSamplerParameteri)SDL_GL_GetProcAddress("glSamplerParameteri");
    HostGetError get_error = (HostGetError)SDL_GL_GetProcAddress("glGetError");
    if (!enable || !depth_func || !cull_face || !blend_func || !bind_buffer || !scissor || !color_mask ||
        !stencil_func || !pixel_store || !gen_buffers || !gen_samplers || !bind_sampler || !sampler_param ||
        !get_error) {
        check(0, api, "the harness loads the GL functions it sets foreign state with");
        return 0;
    }
    unsigned int buffers[2] = { 0u, 0u }, sampler = 0u;
    gen_buffers(2, buffers);
    gen_samplers(1, &sampler);
    sampler_param(sampler, 0x2801u /* TEXTURE_MIN_FILTER */, 0x2601 /* LINEAR */);
    sampler_param(sampler, 0x2800u /* TEXTURE_MAG_FILTER */, 0x2601 /* LINEAR */);
    bind_sampler(0u, sampler);
    bind_buffer(0x88ECu /* PIXEL_UNPACK_BUFFER */, buffers[0]);
    bind_buffer(0x88EBu /* PIXEL_PACK_BUFFER */, buffers[1]);
    enable(0x0BE2u /* BLEND */);
    blend_func(0u /* ZERO */, 0u /* ZERO */);
    enable(0x0B71u /* DEPTH_TEST */);
    depth_func(0x0200u /* NEVER */);
    enable(0x0B90u /* STENCIL_TEST */);
    stencil_func(0x0200u /* NEVER */, 0, 0xFFu);
    enable(0x0C11u /* SCISSOR_TEST */);
    scissor(0, 0, 1, 1);
    enable(0x0B44u /* CULL_FACE */);
    cull_face(0x0408u /* FRONT_AND_BACK */);
    color_mask(0u, 0u, 0u, 0u);
    enable(0x8C89u /* RASTERIZER_DISCARD */);
    /* Only desktop OpenGL switches sRGB writes; on a linear default framebuffer this changes nothing. */
    if (desktop) enable(0x8DB9u /* FRAMEBUFFER_SRGB */);
    pixel_store(0x0CF3u /* UNPACK_SKIP_ROWS */, 2);
    pixel_store(0x0CF4u /* UNPACK_SKIP_PIXELS */, 3);
    pixel_store(0x0D02u /* PACK_ROW_LENGTH */, pack_row);
    pixel_store(0x0D03u /* PACK_SKIP_ROWS */, 2);
    pixel_store(0x0D04u /* PACK_SKIP_PIXELS */, 3);
    const unsigned int err = get_error();
    if (err != 0u) { printf("FAIL %s: setting the foreign state raised GL error 0x%04X\n", api, err); s_fail++; return 0; }
    return 1;
}

/* Presents `frame`, made with `salt`, at `r` in a dw x dh window and compares every window pixel. */
static long present_case(const char *api, const char *label, SDL_Window *w, int dw, int dh,
                         const uint8_t *frame, uint8_t salt, size_t pitch, GlPresentRect r) {
    if (!SDL_SetWindowSize(w, dw, dh)) { check(0, api, "resize"); return -1; }
    SDL_SyncWindow(w);
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(w, &pw, &ph);
    if (pw != dw || ph != dh) { printf("FAIL %s: %s window is %dx%d, not %dx%d\n", api, label, pw, ph, dw, dh); s_fail++; return -1; }
    if (!gl_present_frame(frame, SRC_W, SRC_H, pitch, &r, dw, dh)) { check(0, api, label); return -1; }
    /* Room for 16 more pixels per row and 4 more rows: what a pack state left by another user
     * (leave_foreign_state) makes the read write lands here, not past the buffer. */
    uint8_t *got = (uint8_t *)calloc(((size_t)dw + 16u) * ((size_t)dh + 4u), 4u);
    if (!got || !gl_present_read(got, dw, dh)) { check(0, api, "read back"); free(got); return -1; }
    long bad = 0;
    for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) {
        uint8_t want[3] = { 0, 0, 0 };
        if (r.w > 0 && r.h > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
            int sx = (int)((long long)(x - r.x) * SRC_W / r.w), sy = (int)((long long)(y - r.y) * SRC_H / r.h);
            src_pixel(sx, sy, salt, want);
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

static int run_api(const char *api, GlPresentApi which, GlPresentApi other) {
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                        which == GL_PRESENT_ES_30 ? SDL_GL_CONTEXT_PROFILE_ES : SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, which == GL_PRESENT_ES_30 ? 0 : 3);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    /* Depth and stencil buffers, so the depth and stencil tests leave_foreign_state turns on act. */
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_Window *w = SDL_CreateWindow("gl-present", 1000, 600, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!w) { printf("NOCONTEXT %s: window: %s\n", api, SDL_GetError()); return 0; }
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) { printf("NOCONTEXT %s: context: %s\n", api, SDL_GetError()); SDL_DestroyWindow(w); return 0; }
    const size_t pitch = SRC_W * 4u, padded = 512u * 4u;
    uint8_t *frame_a = make_frame(0x00u, pitch), *frame_b = make_frame(0x5Au, pitch);
    uint8_t *frame_padded = make_frame(0x00u, padded);
    char why[256] = "";
    if (!frame_a || !frame_b || !frame_padded) {
        check(0, api, "frame memory");
    } else {
        refuse_after_good(api, which, "other-api", other, load, "not the asked", frame_a);
        refuse_after_good(api, which, "older-version", which, load_old, "not the asked", frame_a);
        /* glDrawArrays is first called by a present, so an init that kept its NULL would not crash. */
        s_missing = "glDrawArrays";
        refuse_after_good(api, which, "missing-function", which, load_missing_one, "glDrawArrays", frame_a);
        refuse_after_good(api, which, "no-loader", which, NULL, "no function loader", frame_a);
        /* The presenter's objects are deleted while their context is current. */
        gl_present_shutdown();
        if (!SDL_GL_MakeCurrent(w, NULL)) {
            check(0, api, "the harness releases the context");
        } else {
            const int ok = gl_present_init(which, load, why, sizeof why);
            init_refused(api, "no-context", ok, why, "no OpenGL context is current", frame_a);
            if (!SDL_GL_MakeCurrent(w, ctx)) check(0, api, "the harness makes the context current again");
        }
        why[0] = '\0';
        if (!gl_present_init(which, load, why, sizeof why)) {
            printf("FAIL %s: init: %s\n", api, why);
            s_fail++;
        } else {
            int depth = 0, stencil = 0;
            SDL_GL_GetAttribute(SDL_GL_DEPTH_SIZE, &depth);
            SDL_GL_GetAttribute(SDL_GL_STENCIL_SIZE, &stencil);
            printf("API %s version=[%s] renderer=[%s] depth=%d stencil=%d\n", api, gl_present_version(),
                   gl_present_renderer(), depth, stencil);
            present_case(api, "nearest-2x", w, 1000, 600, frame_a, 0x00u, pitch, (GlPresentRect){ 20, 28, 960, 544, 1 });
            present_case(api, "linear-1x-odd-offset", w, 507, 290, frame_a, 0x00u, pitch, (GlPresentRect){ 13, 7, 480, 272, 0 });
            present_case(api, "padded-rows", w, 480, 272, frame_padded, 0x00u, padded, (GlPresentRect){ 0, 0, 480, 272, 1 });
            /* The same size as the frame before and no pixel in common: a presenter that kept the
             * earlier texture, or refreshed only part of it, shows some of frame A. */
            present_case(api, "second-frame", w, 480, 272, frame_b, 0x5Au, pitch, (GlPresentRect){ 0, 0, 480, 272, 1 });
            present_case(api, "empty-rect", w, 480, 272, frame_a, 0x00u, pitch, (GlPresentRect){ 0, 0, 0, 0, 1 });
            if (leave_foreign_state(api, which == GL_PRESENT_DESKTOP_33, 960 + 16))
                present_case(api, "foreign-state", w, 960, 544, frame_a, 0x00u, pitch, (GlPresentRect){ 0, 0, 960, 544, 1 });
            /* Each refusal below has otherwise valid arguments, so only its one fault refuses it. */
            const GlPresentRect full = { 0, 0, SRC_W, SRC_H, 1 };
            const GlPresentRect outside = { 30, 0, 480, 272, 1 };
            check(!gl_present_frame(frame_a, SRC_W, SRC_H, pitch, &outside, 480, 272), api, "a rectangle past the right edge is refused");
            const GlPresentRect negative = { -1, 0, 100, 100, 1 };
            check(!gl_present_frame(frame_a, SRC_W, SRC_H, pitch, &negative, 480, 272), api, "a negative origin is refused");
            check(!gl_present_frame(frame_a, SRC_W, SRC_H, pitch - 4u, &full, 480, 272), api, "a pitch shorter than a row is refused");
            check(!gl_present_frame(frame_a, SRC_W, SRC_H, pitch + 2u, &full, 480, 272), api, "a pitch that is not a multiple of 4 is refused");
            printf("REFUSED %s 4\n", api);
        }
    }
    gl_present_shutdown();
    free(frame_a); free(frame_b); free(frame_padded);
    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(w);
    return 1;
}

int main(void) {
    /* Unbuffered, so the lines before a crash are kept. */
    setvbuf(stdout, NULL, _IONBF, 0);
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (!SDL_Init(SDL_INIT_VIDEO)) { printf("NOCONTEXT sdl: %s\n", SDL_GetError()); return 77; }
    int ran = run_api("desktop-gl-3.3-core", GL_PRESENT_DESKTOP_33, GL_PRESENT_ES_30);
    ran += run_api("gles-3.0", GL_PRESENT_ES_30, GL_PRESENT_DESKTOP_33);
    SDL_Quit();
    if (!ran) return 77;
    return s_fail ? 1 : 0;
}
'''


def _sdl3_flags() -> list[str] | str:
    """Return the SDL3 compile and link flags, or the skip reason naming what is missing."""

    if not PKG_CONFIG:
        return "no pkg-config on PATH to find SDL3; the OpenGL presenter test did not run, not a pass"
    probe = subprocess.run([PKG_CONFIG, "--cflags", "--libs", "sdl3"], capture_output=True, text=True)
    if probe.returncode != 0:
        return ("no SDL3 development package (pkg-config sdl3); the OpenGL presenter test did not run, "
                "not a pass")
    return probe.stdout.split()


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class GlPresentTests(unittest.TestCase):
    output = ""
    returncode = -1

    @classmethod
    def setUpClass(cls) -> None:
        assert CC is not None
        flags = _sdl3_flags()
        if isinstance(flags, str):
            raise unittest.SkipTest(flags)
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
        if os.environ.get("NK_GL_PRESENT_LOG") == "1":
            print(cls.output, end="", flush=True)
        if run.returncode == SKIP_STATUS:
            raise unittest.SkipTest(f"no OpenGL context through SDL3 ({cls.output.strip()}); "
                                    "the OpenGL presenter test did not run, not a pass")
        cls.returncode = run.returncode

    def test_every_presented_pixel_is_the_frame_pixel_it_covers(self) -> None:
        self.assertEqual(self.returncode, 0, self.output)
        cases = re.findall(r"^CASE (\S+) (\S+) pixels=(\d+) mismatches=(\d+)$", self.output, re.MULTILINE)
        # Outside CI a host may lack one context. A missing CASE line cannot
        # excuse an API: only the harness's explicit context refusal can.
        missing = re.findall(r"^NOCONTEXT (\S+):", self.output, re.MULTILINE)
        expected_apis = GL_APIS.difference(missing)
        self.assertEqual({api for api, _label, _pixels, _bad in cases}, expected_apis,
                         f"pixel cases must cover each available OpenGL API\n{self.output}")
        labels = ("nearest-2x", "linear-1x-odd-offset", "padded-rows", "second-frame", "empty-rect", "foreign-state")
        for api in sorted(expected_apis):
            with self.subTest(api=api):
                self.assertCountEqual((label for a, label, _p, _b in cases if a == api), labels, self.output)
        for api, label, pixels, bad in cases:
            with self.subTest(api=api, case=label):
                self.assertGreater(int(pixels), 0)
                self.assertEqual(int(bad), 0)

    def test_both_apis_ran_when_the_host_offers_them(self) -> None:
        ran = set(re.findall(r"^API (\S+) ", self.output, re.MULTILINE))
        missing = set(re.findall(r"^NOCONTEXT (\S+):", self.output, re.MULTILINE))
        self.assertEqual(ran | missing, GL_APIS, self.output)
        self.assertFalse(ran & missing, self.output)
        self.assertTrue(ran, self.output)

    def test_init_is_refused_with_its_reason_and_holds_nothing(self) -> None:
        refused = re.findall(r"^INITREFUSED (\S+) (\S+): ", self.output, re.MULTILINE)
        apis = set(re.findall(r"^API (\S+) ", self.output, re.MULTILINE))
        self.assertTrue(apis, self.output)
        for api in apis:
            with self.subTest(api=api):
                self.assertEqual(
                    {label for a, label in refused if a == api},
                    {"other-api", "older-version", "missing-function", "no-loader", "no-context"},
                    self.output,
                )
        self.assertNotIn("FAIL ", self.output)

    def test_invalid_frames_are_refused(self) -> None:
        for api in re.findall(r"^API (\S+) ", self.output, re.MULTILINE):
            with self.subTest(api=api):
                self.assertIn(f"REFUSED {api} 4", self.output)
        self.assertNotIn("FAIL ", self.output)


class GlPresentOutputTests(unittest.TestCase):
    def test_api_without_any_pixel_cases_fails(self) -> None:
        harness = GlPresentTests("test_every_presented_pixel_is_the_frame_pixel_it_covers")
        harness.returncode = 0
        labels = ("nearest-2x", "linear-1x-odd-offset", "padded-rows", "second-frame", "empty-rect", "foreign-state")
        for missing, covered in (("desktop-gl-3.3-core", "gles-3.0"), ("gles-3.0", "desktop-gl-3.3-core")):
            with self.subTest(missing=missing):
                harness.output = "\n".join([
                    f"API {missing} version=[3.3] renderer=[synthetic]",
                    f"API {covered} version=[3.3] renderer=[synthetic]",
                    *(f"CASE {covered} {label} pixels=1 mismatches=0" for label in labels),
                ])
                with self.assertRaisesRegex(AssertionError, "pixel cases must cover each available OpenGL API"):
                    harness.test_every_presented_pixel_is_the_frame_pixel_it_covers()


if __name__ == "__main__":
    unittest.main()
