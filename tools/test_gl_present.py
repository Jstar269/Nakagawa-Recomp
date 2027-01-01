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

``GeShaderOnGlTests`` then draws PSP display lists with the GE's own shader on the same two APIs and
compares them with ge.c's software rasterizer.

A host with no C compiler skips with a `TOOLCHAIN_MISSING:` reason. A host with no pkg-config, no
SDL3 development package or no OpenGL context through SDL (no EGL or GL driver) skips with a reason
that names what is missing and carries no prefix. The hosted Python shards have gcc but lack SDL3
and OpenGL support. The native GPU job sets `NK_GL_PRESENT_LOG=1` to print the harness output and
requires both APIs on llvmpipe with no skips. It reads the presenter's `API` lines from that output;
the GE harness writes `GEAPI` instead, so neither speaks for the other, and `GeShaderOnGlTests`
itself fails under that setting when an API is missing.
"""

from collections.abc import Mapping
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parent))

import shader_embed  # noqa: E402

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


# What the production ge.c needs to link without the rest of the runtime. This file has its own copy:
# hosted CI runs it in the native gpu job, which an edit to another test module does not start
# (tools/test_ci_paths.py holds that). SDL_GetTicksNS is SDL3's own here.
GE_SHADER_PRELUDE = r'''
#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"
#include "debug.h"
#include "ge_shared.h"

uint8_t *g_mem;
CpuState *s_cpu = NULL;
int g_sr_heap_watch_storage = 0;
int g_sr_metadata_watch = 0;
int g_hle_depth = 0;
int g_sr_last_writer_enabled_storage = 0;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
uint32_t g_sr_mem_watch_context_pc = 0;
unsigned g_sr_mem_watch_context_limit = 0;
unsigned g_sr_mem_watch_context_count = 0;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value = 0;
uint32_t g_sr_store_context_pc_storage = 0;
unsigned g_sr_store_context_limit = 0;
unsigned g_sr_store_context_count = 0;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset = 0;
unsigned g_sr_store_context_mem_words = 0;

void sr_oor(uint32_t a, uint32_t v, int store) { (void)a; (void)v; (void)store; }
void sr_heap_note_write(uint32_t a, uint32_t w, uint32_t v, uint32_t pc) {
    (void)a; (void)w; (void)v; (void)pc;
}
void sr_heap_note_bulk_write(uint32_t a, uint32_t w, uint32_t pc) {
    (void)a; (void)w; (void)pc;
}
void sr_add_mem_watch(uint32_t s, uint32_t e, const char *l) {
    (void)s; (void)e; (void)l;
}
void sr_note_mem_write(uint32_t a, uint32_t w, uint32_t v, uint32_t pc) {
    (void)a; (void)w; (void)v; (void)pc;
}
int sr_find_last_writer(uint32_t a, uint32_t w, uint32_t *pa, uint32_t *pw,
                        uint32_t *pv, uint32_t *pp) {
    (void)a; (void)w; (void)pa; (void)pw; (void)pv; (void)pp;
    return 0;
}
uint32_t sched_current_uid(void) { return 0; }
uint32_t sr_get_ge_status(void) { return 0; }

extern void ge_set_frame(uint32_t frame);
extern uint32_t ge_run_list(uint32_t addr, int resume);
'''

# The GE's shader on GL (GeShaderOnGlTests).
GE_SHADER_HARNESS = r'''/* ---- the GL side: the GE's own shader on a 512 x 272 RGBA8 and D16 pair ---- */
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_error.h>
#if defined(_WIN32) && !defined(_WIN64)
#define HOST_APIENTRY __stdcall
#else
#define HOST_APIENTRY
#endif
#define FB_W 512
#define FB_H 272
#define LIST1 0x08010000u
#define VERTS 0x08020000u
#define TEXEL 0x08040000u
#define FB_ADDR 0x04044000u
#define ZB_ADDR 0x04110000u

/* The GL values the harness uses, the same in OpenGL 3.3 core and OpenGL ES 3.0. */
#define GE_GL_TRIANGLES 0x0004u
#define GE_GL_NEVER 0x0200u
#define GE_GL_LESS 0x0201u
#define GE_GL_EQUAL 0x0202u
#define GE_GL_LEQUAL 0x0203u
#define GE_GL_GREATER 0x0204u
#define GE_GL_NOTEQUAL 0x0205u
#define GE_GL_GEQUAL 0x0206u
#define GE_GL_ALWAYS 0x0207u
#define GE_GL_CULL_FACE 0x0B44u
#define GE_GL_DEPTH_TEST 0x0B71u
#define GE_GL_DITHER 0x0BD0u
#define GE_GL_SCISSOR_TEST 0x0C11u
#define GE_GL_UNPACK_ALIGNMENT 0x0CF5u
#define GE_GL_PACK_ALIGNMENT 0x0D05u
#define GE_GL_TEXTURE_2D 0x0DE1u
#define GE_GL_UNSIGNED_BYTE 0x1401u
#define GE_GL_UNSIGNED_SHORT 0x1403u
#define GE_GL_UNSIGNED_INT 0x1405u
#define GE_GL_FLOAT 0x1406u
#define GE_GL_DEPTH_COMPONENT 0x1902u
#define GE_GL_RGBA 0x1908u
#define GE_GL_RENDERER 0x1F01u
#define GE_GL_VERSION 0x1F02u
#define GE_GL_NEAREST 0x2600u
#define GE_GL_LINEAR 0x2601u
#define GE_GL_NEAREST_MIPMAP_NEAREST 0x2700u
#define GE_GL_TEXTURE_MAG_FILTER 0x2800u
#define GE_GL_TEXTURE_MIN_FILTER 0x2801u
#define GE_GL_TEXTURE_WRAP_S 0x2802u
#define GE_GL_TEXTURE_WRAP_T 0x2803u
#define GE_GL_REPEAT 0x2901u
#define GE_GL_RGBA8 0x8058u
#define GE_GL_CLAMP_TO_EDGE 0x812Fu
#define GE_GL_TEXTURE_MAX_LEVEL 0x813Du
#define GE_GL_DEPTH_COMPONENT16 0x81A5u
#define GE_GL_TEXTURE0 0x84C0u
#define GE_GL_TEXTURE2 0x84C2u
#define GE_GL_ARRAY_BUFFER 0x8892u
#define GE_GL_STREAM_DRAW 0x88E0u
#define GE_GL_UNIFORM_BUFFER 0x8A11u
#define GE_GL_FRAGMENT_SHADER 0x8B30u
#define GE_GL_VERTEX_SHADER 0x8B31u
#define GE_GL_COMPILE_STATUS 0x8B81u
#define GE_GL_LINK_STATUS 0x8B82u
#define GE_GL_FRAMEBUFFER_COMPLETE 0x8CD5u
#define GE_GL_COLOR_ATTACHMENT0 0x8CE0u
#define GE_GL_DEPTH_ATTACHMENT 0x8D00u
#define GE_GL_FRAMEBUFFER 0x8D40u

#define GL_LIST(X) \
    X(const unsigned char *, glGetString, (unsigned)) X(unsigned, glGetError, (void)) \
    X(void, glEnable, (unsigned)) X(void, glDisable, (unsigned)) X(void, glViewport, (int, int, int, int)) \
    X(void, glScissor, (int, int, int, int)) X(void, glDepthFunc, (unsigned)) X(void, glDepthMask, (unsigned char)) \
    X(void, glColorMask, (unsigned char, unsigned char, unsigned char, unsigned char)) \
    X(void, glPixelStorei, (unsigned, int)) X(void, glGenTextures, (int, unsigned *)) \
    X(void, glBindTexture, (unsigned, unsigned)) X(void, glActiveTexture, (unsigned)) \
    X(void, glTexImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *)) \
    X(void, glTexParameteri, (unsigned, unsigned, int)) \
    X(void, glCopyTexSubImage2D, (unsigned, int, int, int, int, int, int, int)) \
    X(unsigned, glCreateShader, (unsigned)) \
    X(void, glShaderSource, (unsigned, int, const char *const *, const int *)) X(void, glCompileShader, (unsigned)) \
    X(void, glGetShaderiv, (unsigned, unsigned, int *)) X(void, glGetShaderInfoLog, (unsigned, int, int *, char *)) \
    X(unsigned, glCreateProgram, (void)) X(void, glAttachShader, (unsigned, unsigned)) X(void, glLinkProgram, (unsigned)) \
    X(void, glGetProgramiv, (unsigned, unsigned, int *)) X(void, glGetProgramInfoLog, (unsigned, int, int *, char *)) \
    X(void, glUseProgram, (unsigned)) X(int, glGetUniformLocation, (unsigned, const char *)) \
    X(void, glUniform1i, (int, int)) X(unsigned, glGetUniformBlockIndex, (unsigned, const char *)) \
    X(void, glUniformBlockBinding, (unsigned, unsigned, unsigned)) \
    X(void, glGenBuffers, (int, unsigned *)) X(void, glBindBuffer, (unsigned, unsigned)) \
    X(void, glBindBufferBase, (unsigned, unsigned, unsigned)) X(void, glBufferData, (unsigned, ptrdiff_t, const void *, unsigned)) \
    X(void, glGenVertexArrays, (int, unsigned *)) X(void, glBindVertexArray, (unsigned)) \
    X(void, glEnableVertexAttribArray, (unsigned)) \
    X(void, glVertexAttribPointer, (unsigned, int, unsigned, unsigned char, int, const void *)) \
    X(void, glVertexAttribIPointer, (unsigned, int, unsigned, int, const void *)) \
    X(void, glGenFramebuffers, (int, unsigned *)) X(void, glBindFramebuffer, (unsigned, unsigned)) \
    X(void, glFramebufferTexture2D, (unsigned, unsigned, unsigned, unsigned, int)) \
    X(unsigned, glCheckFramebufferStatus, (unsigned)) X(void, glDrawArrays, (unsigned, int, int)) \
    X(void, glReadPixels, (int, int, int, int, unsigned, unsigned, void *))
#define X(r, n, a) typedef r (HOST_APIENTRY *Pfn_##n) a; static Pfn_##n n;
GL_LIST(X)
#undef X

static int s_fail;
static unsigned s_prog, s_pack, s_vao, s_vbo, s_ubo, s_fbo, s_fbo_pack, s_col, s_dep, s_snap, s_tex, s_packed;
static unsigned long s_taken;

static unsigned program(const char *vs, const char *fs) {
    const char *src[2] = { vs, fs };
    unsigned p = glCreateProgram();
    int ok = 0;
    char log[1024];
    for (int i = 0; i < 2; i++) {
        unsigned s = glCreateShader(i ? GE_GL_FRAGMENT_SHADER : GE_GL_VERTEX_SHADER);
        glShaderSource(s, 1, &src[i], NULL);
        glCompileShader(s);
        glGetShaderiv(s, GE_GL_COMPILE_STATUS, &ok);
        if (!ok) { log[0] = 0; glGetShaderInfoLog(s, sizeof log, NULL, log); printf("FAIL %s shader: %s\n", i ? "fragment" : "vertex", log); return 0; }
        glAttachShader(p, s);
    }
    glLinkProgram(p);
    glGetProgramiv(p, GE_GL_LINK_STATUS, &ok);
    if (!ok) { log[0] = 0; glGetProgramInfoLog(p, sizeof log, NULL, log); printf("FAIL link: %s\n", log); return 0; }
    return p;
}

static unsigned texture(int internal, int w, int h, unsigned fmt, unsigned type) {
    unsigned t;
    glGenTextures(1, &t);
    glBindTexture(GE_GL_TEXTURE_2D, t);
    glTexImage2D(GE_GL_TEXTURE_2D, 0, internal, w, h, 0, fmt, type, NULL);
    glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_MIN_FILTER, GE_GL_NEAREST);
    glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_MAG_FILTER, GE_GL_NEAREST);
    glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_WRAP_S, GE_GL_CLAMP_TO_EDGE);
    glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_WRAP_T, GE_GL_CLAMP_TO_EDGE);
    return t;
}

/* ge_gpu.c GpuVert and PushPC, the shader's two inputs. Vulkan reads one texture plane from each vertex
 * of a triangle; here the vertex that `flat` takes has all three. */
typedef struct { float x, y, z, rw, u, v, fog; uint32_t rgba; float box[4]; uint32_t plane[3][4]; } GlVert;
typedef struct { int32_t cfg[4]; float texenv[4], fogcol[4], texsize[4]; int32_t dith[4], bl[4]; float fixa[4], fixb[4]; } GlPC;

static int gl_setup(const char *vs, const char *fs, const char *pvs, const char *pfs) {
#define X(r, n, a) n = (Pfn_##n)SDL_GL_GetProcAddress(#n); if (!n) { printf("FAIL no %s\n", #n); return 0; }
    GL_LIST(X)
#undef X
    if (!(s_prog = program(vs, fs)) || !(s_pack = program(pvs, pfs))) return 0;
    glPixelStorei(GE_GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GE_GL_PACK_ALIGNMENT, 1);
    glUseProgram(s_pack);
    glUniform1i(glGetUniformLocation(s_pack, "depth"), 0);
    glUseProgram(s_prog);
    glUniform1i(glGetUniformLocation(s_prog, "u_tex"), 0);
    glUniform1i(glGetUniformLocation(s_prog, "u_pal"), 1);
    glUniform1i(glGetUniformLocation(s_prog, "u_dst"), 2);
    glUniformBlockBinding(s_prog, glGetUniformBlockIndex(s_prog, "PC"), 0);
    glGenBuffers(1, &s_ubo);
    glGenBuffers(1, &s_vbo);
    glGenVertexArrays(1, &s_vao);
    glBindVertexArray(s_vao);
    glBindBuffer(GE_GL_ARRAY_BUFFER, s_vbo);
    static const struct { int n; unsigned type; int norm, off; } at[4] = {
        { 4, GE_GL_FLOAT, 0, 0 }, { 2, GE_GL_FLOAT, 0, 16 }, { 1, GE_GL_FLOAT, 0, 24 }, { 4, GE_GL_UNSIGNED_BYTE, 1, 28 } };
    for (unsigned i = 0; i < 4; i++) {
        glEnableVertexAttribArray(i);
        glVertexAttribPointer(i, at[i].n, at[i].type, (unsigned char)at[i].norm, sizeof(GlVert), (const void *)(uintptr_t)at[i].off);
    }
    static const unsigned bits[4][2] = { { 4, 32 }, { 6, 48 }, { 7, 64 }, { 8, 80 } };     /* in_box, in_plane_u, _v, _q: raw bits */
    for (unsigned i = 0; i < 4; i++) {
        glEnableVertexAttribArray(bits[i][0]);
        glVertexAttribIPointer(bits[i][0], 4, GE_GL_UNSIGNED_INT, sizeof(GlVert), (const void *)(uintptr_t)bits[i][1]);
    }
    glActiveTexture(GE_GL_TEXTURE0);
    s_col = texture(GE_GL_RGBA8, FB_W, FB_H, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE);
    s_dep = texture(GE_GL_DEPTH_COMPONENT16, FB_W, FB_H, GE_GL_DEPTH_COMPONENT, GE_GL_UNSIGNED_SHORT);
    s_snap = texture(GE_GL_RGBA8, FB_W, FB_H, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE);
    s_packed = texture(GE_GL_RGBA8, FB_W, FB_H, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE);
    s_tex = texture(GE_GL_RGBA8, 1, 1, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE);
    glGenFramebuffers(1, &s_fbo_pack);
    glBindFramebuffer(GE_GL_FRAMEBUFFER, s_fbo_pack);
    glFramebufferTexture2D(GE_GL_FRAMEBUFFER, GE_GL_COLOR_ATTACHMENT0, GE_GL_TEXTURE_2D, s_packed, 0);
    if (glCheckFramebufferStatus(GE_GL_FRAMEBUFFER) != GE_GL_FRAMEBUFFER_COMPLETE) { printf("FAIL pack framebuffer\n"); return 0; }
    glGenFramebuffers(1, &s_fbo);
    glBindFramebuffer(GE_GL_FRAMEBUFFER, s_fbo);
    glFramebufferTexture2D(GE_GL_FRAMEBUFFER, GE_GL_COLOR_ATTACHMENT0, GE_GL_TEXTURE_2D, s_col, 0);
    glFramebufferTexture2D(GE_GL_FRAMEBUFFER, GE_GL_DEPTH_ATTACHMENT, GE_GL_TEXTURE_2D, s_dep, 0);
    if (glCheckFramebufferStatus(GE_GL_FRAMEBUFFER) != GE_GL_FRAMEBUFFER_COMPLETE) { printf("FAIL RGBA8 + D16 framebuffer\n"); return 0; }
    glDisable(GE_GL_DITHER);            /* on by default */
    glViewport(0, 0, FB_W, FB_H);       /* row 0 of the image is guest row 0: nothing flips */
    return glGetError() == 0u;
}

/* The box the next vertices take, and ge_gpu.c's own packing of a triangle's level of detail into it. */
static const float k_uv_box_free[4] = { 1, 1, 0, 0 };
static float s_uv_box[4] = { 1, 1, 0, 0 };
@TRI_LOD_BOX@
/* ge_gpu.c's own texture planes of a triangle, of whose vertices it reads the place and writes the plane. */
typedef struct { float x, y; uint32_t plane[4]; } GpuVert;
enum { s_scale = 1, s_tscale = 1 };    /* what tri_uvq asks for: a picture at 1x, no host twin */
static const GpuVert *const s_tvcpu = NULL;
#define s_ge ge_state_ptr()
@TRI_UVQ@
@SPRITE_LEFT@
@SPRITE_PLANES@
#undef s_ge
/* ge_gpu.c build_state's F_LODFRAG: an automatic or slope level of detail, chosen per fragment. */
static int lod_per_fragment(const GeState *g) {
    return g->tex_enable && !g->clear && ge_tex_mip_active(g) && (g->tex_level_mode == 0u || g->tex_level_mode == 2u);
}
static GlVert vert(const GeVtx *p, const GeVtx *c) {
    const uint32_t rgba = (uint32_t)c->r | (uint32_t)c->g << 8 | (uint32_t)c->b << 16 | (uint32_t)c->a << 24;
    GlVert o = { ge_corner_snap(p->x, p->rw), ge_corner_snap(p->y, p->rw), p->z, p->rw, p->u, p->v, p->fog, rgba, { 0 }, { { 0 } } };
    memcpy(o.box, s_uv_box, sizeof o.box);
    return o;
}
static void rgb01(float o[4], uint32_t c) { for (int i = 0; i < 3; i++) o[i] = (float)((c >> (8 * i)) & 0xFFu) / 255.0f; }

/* One primitive with the state ge.c holds now, every destination read through a snapshot. The
 * state is ge_gpu.c build_state's for the cells below: whole-channel write masks, and mip levels
 * only with a level of detail per fragment. */
static void draw(const GlVert *v, int n, int persp, int sprite) {
    const GeState *g = ge_state_ptr();
    const int clear = g->clear, tex = g->tex_enable && !clear, stencil = !clear && g->stencil_enable;
    const int blend = !clear && g->blend_enable, logic = !clear && g->logic_op_enable;
    const int ctest = !clear && g->color_test_enable && (g->color_test & 3u) != 1u;
    const int nearest = !(g->tex_filter & 0x100u), lod = lod_per_fragment(g);
    GlPC pc;
    memset(&pc, 0, sizeof pc);
    uint32_t flags = (clear ? 32u : 0u) | (persp && !(clear && sprite) ? 16u : 0u) | (persp && g->fog_enable && !clear ? 8u : 0u) |
        (tex ? 1u : 0u) | (tex && (g->tex_func & 0x100u) ? 2u : 0u) | (tex && (g->tex_func & 0x10000u) ? 4u : 0u) |
        (tex && nearest ? 64u : 0u) | (g->dither_enable ? 512u : 0u) | (g->fbfmt & 3u) << 10 | (blend ? 4096u : 0u) |
        (stencil ? 8192u : 0u) | (ctest ? 1u << 20 | (g->color_test & 3u) << 21 : 0u) | (lod ? 16384u : 0u);
    /* build_state's bits for psp.frag's own filter: every texture here is one of the guest's, at its size. */
    const uint32_t exact = !tex ? 0u : 1u << 7 | (g->tex_wrap & 1u) << 3 | ((g->tex_wrap >> 8) & 1u) << 4 |
                                       (g->tex_filter & 1u) << 5 | ((g->tex_filter >> 8) & 1u) << 6;
    pc.cfg[0] = (int32_t)((g->tex_func & 7u) | exact | flags << 8);
    pc.cfg[1] = (int32_t)(!clear && g->atest_enable ? g->atest & 0xFFFFFFu : 1u);
    if (ctest && tex) pc.cfg[1] |= (int32_t)(((g->tex_wrap & 1u) | ((g->tex_wrap >> 8) & 1u) << 1) << 24);
    pc.cfg[2] = (int32_t)g->minz;
    pc.cfg[3] = (int32_t)g->maxz;
    rgb01(pc.texenv, g->tex_env);
    rgb01(pc.fogcol, g->fog_color);
    rgb01(pc.fixa, g->blend_fixa);
    rgb01(pc.fixb, g->blend_fixb);
    if (ctest) { pc.fixa[3] = (float)(g->color_ref & g->color_test_mask); pc.fixb[3] = (float)g->color_test_mask; }
    if (lod) {
        pc.cfg[1] |= (int32_t)(((g->tex_level_mode == 2u ? 1u : 0u) | (g->tex_filter & 2u) | (g->tex_max_level & 7u) << 2) << 24);
        pc.texenv[3] = g->tex_lod_slope;
        pc.fogcol[3] = (float)(int)(g->tex_lod_bias * 16.0f);
    }
    pc.texsize[0] = tex ? (float)g->tex_w : 1.0f;
    pc.texsize[1] = tex ? (float)g->tex_h : 1.0f;
    for (int r = 0; r < 4; r++) memcpy(&pc.dith[r], g->dith[r], 4);
    pc.bl[0] = (int32_t)((blend ? (g->blend_mode & 15u) | ((g->blend_mode >> 4) & 15u) << 8 | ((g->blend_mode >> 8) & 7u) << 16 : 0u) |
                         (logic ? 1u << 28 | (g->logic_op & 15u) << 24 : 0u));
    pc.bl[1] = 1;
    pc.bl[2] = (int32_t)(g->stencil_test & 0xFFFFFFu);
    pc.bl[3] = (int32_t)((g->stencil_op & 0x070707u) | ((uint32_t)g->mask_alpha & 0xFFu) << 24);

    glBindBuffer(GE_GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GE_GL_ARRAY_BUFFER, (ptrdiff_t)n * (ptrdiff_t)sizeof *v, v, GE_GL_STREAM_DRAW);
    glBindBufferBase(GE_GL_UNIFORM_BUFFER, 0, s_ubo);
    glBufferData(GE_GL_UNIFORM_BUFFER, sizeof pc, &pc, GE_GL_STREAM_DRAW);
    if (blend || stencil || logic) {
        glActiveTexture(GE_GL_TEXTURE2);
        glBindTexture(GE_GL_TEXTURE_2D, s_snap);
        /* only the rows and columns the primitive can reach are read back */
        float x0 = v[0].x, y0 = v[0].y, x1 = x0, y1 = y0;
        for (int i = 1; i < n; i++) {
            x0 = fminf(x0, v[i].x); x1 = fmaxf(x1, v[i].x); y0 = fminf(y0, v[i].y); y1 = fmaxf(y1, v[i].y);
        }
        const int ix = (int)fmaxf(x0, 0.0f), iy = (int)fmaxf(y0, 0.0f);
        const int ex = (int)fminf(x1 + 1.0f, (float)FB_W), ey = (int)fminf(y1 + 1.0f, (float)FB_H);
        if (ex > ix && ey > iy) glCopyTexSubImage2D(GE_GL_TEXTURE_2D, 0, ix, iy, ix, iy, ex - ix, ey - iy);
    }
    glActiveTexture(GE_GL_TEXTURE0);
    glBindTexture(GE_GL_TEXTURE_2D, s_tex);
    if (tex) {
        uint32_t *px = (uint32_t *)malloc((size_t)g->tex_w * (size_t)g->tex_h * 4u);
        ge_decode_tex_rgba(px);
        glTexImage2D(GE_GL_TEXTURE_2D, 0, GE_GL_RGBA8, g->tex_w, g->tex_h, 0, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE, px);
        for (uint32_t l = 1; lod && l <= g->tex_max_level; l++) {       /* the cells halve every level */
            ge_decode_tex_level_rgba(l, px);
            glTexImage2D(GE_GL_TEXTURE_2D, (int)l, GE_GL_RGBA8, g->tex_w >> l, g->tex_h >> l, 0, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE, px);
        }
        free(px);
        glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_MIN_FILTER, nearest ? GE_GL_NEAREST : GE_GL_LINEAR);
        if (lod) {                      /* TEXFILTER's mipmap filters are in GL's order */
            glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_MAX_LEVEL, (int)g->tex_max_level);
            glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_MIN_FILTER, (int)(GE_GL_NEAREST_MIPMAP_NEAREST + (g->tex_filter & 3u)));
        }
        glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_MAG_FILTER, nearest ? GE_GL_NEAREST : GE_GL_LINEAR);
        glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_WRAP_S, (g->tex_wrap & 1u) ? GE_GL_CLAMP_TO_EDGE : GE_GL_REPEAT);
        glTexParameteri(GE_GL_TEXTURE_2D, GE_GL_TEXTURE_WRAP_T, ((g->tex_wrap >> 8) & 1u) ? GE_GL_CLAMP_TO_EDGE : GE_GL_REPEAT);
    }
    static const unsigned zf[8] = { GE_GL_NEVER, GE_GL_ALWAYS, GE_GL_EQUAL, GE_GL_NOTEQUAL, GE_GL_LESS, GE_GL_LEQUAL, GE_GL_GREATER, GE_GL_GEQUAL };
    const int zclear = clear && (g->clear_mode & 0x400u) != 0u, ztest = clear ? zclear : g->ztest_enable;
    if (ztest) glEnable(GE_GL_DEPTH_TEST); else glDisable(GE_GL_DEPTH_TEST);
    glDepthFunc(clear ? GE_GL_ALWAYS : zf[g->ztest & 7u]);
    glDepthMask((unsigned char)(zclear || (!clear && g->ztest_enable && !g->zwrite_disable)));
    /* ge.c keeps the triangles whose y-down cross product is positive. Row 0 is GL's y = 0, so that
     * is GL's counterclockwise, its default front face. */
    if (!sprite && g->cull_enable && !clear) glEnable(GE_GL_CULL_FACE); else glDisable(GE_GL_CULL_FACE);
    const unsigned char rgb = !clear || (g->clear_mode & 0x100u);
    glColorMask(rgb && !(g->mask_rgb & 0x80u), rgb && !(g->mask_rgb & 0x8000u), rgb && !(g->mask_rgb & 0x800000u),
                clear ? (g->clear_mode & 0x200u) != 0u : stencil);
    glEnable(GE_GL_SCISSOR_TEST);
    glScissor(g->scis_x1, g->scis_y1, g->scis_x2 - g->scis_x1 + 1, g->scis_y2 - g->scis_y1 + 1);
    glDrawArrays(GE_GL_TRIANGLES, 0, n);
    s_taken++;
}

static int hook_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    const int flat = !ge_state_ptr()->shade_gouraud;
    if (lod_per_fragment(ge_state_ptr())) tri_lod_box(a, b, c, persp, ge_state_ptr()->scis_x1);
    /* A last: a flat varying is the last vertex's on GL, the first's on Vulkan, and v_vtxa is A. */
    GlVert v[3] = { vert(b, flat ? c : b), vert(c, c), vert(a, flat ? c : a) };
    memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    if (ge_state_ptr()->tex_enable && !ge_state_ptr()->clear) {
        GpuVert t[3] = { { v[2].x, v[2].y, { 0 } }, { v[0].x, v[0].y, { 0 } }, { v[1].x, v[1].y, { 0 } } };
        tri_uvq(t, a, b, c, persp, 0);
        for (int i = 0; i < 3; i++) memcpy(v[2].plane[i], t[i].plane, sizeof t[i].plane);
    }
    draw(v, 3, persp, 0);
    return 1;
}
static int hook_sprite(const GeVtx *p, const GeVtx *q, int persp) {
    GeVtx c[4];
    if (persp) return 0;                /* the cells draw through-mode sprites only */
    const GeSprite s = ge_sprite_prepare(p, q, 0);
    float x = s.x.lo, u = s.x.from;
    sprite_left(&s, &x, &u);
    for (int i = 0; i < 4; i++) {
        c[i] = *q;
        c[i].rw = 1;
        c[i].x = (i & 1) ? s.x.hi : x;
        c[i].y = (i & 2) ? s.y.hi : s.y.lo;
        const float across = (i & 1) ? s.x.to : u, down = (i & 2) ? s.y.to : s.y.from;
        c[i].u = s.turned ? down : across;
        c[i].v = s.turned ? across : down;
    }
    GlVert v[6] = { vert(&c[0], q), vert(&c[1], q), vert(&c[2], q), vert(&c[1], q), vert(&c[3], q), vert(&c[2], q) };
    GpuVert planes[3] = {0};
    sprite_planes(planes, &s, 0);
    for (int i = 0; i < 3; i++) {
        memcpy(v[2].plane[i], planes[i].plane, sizeof planes[i].plane);
        memcpy(v[5].plane[i], planes[i].plane, sizeof planes[i].plane);
    }
    draw(v, 6, 0, 1);
    return 1;
}
static int hook_declines(const GeVtx *a, const GeVtx *b, int persp) { (void)a; (void)b; (void)persp; return 0; }

/* ---- display lists ---- */
static uint32_t s_pc, s_vp, s_rng;
static uint32_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5; return s_rng; }
static uint32_t f24(float f) { uint32_t u; memcpy(&u, &f, 4); return u >> 8; }
static void W(uint32_t cmd, uint32_t data) {
    const uint32_t w = cmd << 24 | (data & 0xFFFFFFu);
    memcpy(SR_HOST(s_pc), &w, 4);
    s_pc += 4;
}
/* Through-mode vertices: float u, v, 8888 colour, float x, y, z (24 bytes). */
static void V(float u, float v, uint32_t rgba, float x, float y, float z) {
    float f[6] = { u, v, 0, x, y, z };
    memcpy(&f[2], &rgba, 4);
    memcpy(SR_HOST(s_vp), f, sizeof f);
    s_vp += sizeof f;
}
static void prim(uint32_t type, uint32_t n) { W(0x04, type << 16 | n); }
static uint32_t s_fmt;

static void begin(uint32_t fmt) {
    s_pc = LIST1; s_vp = VERTS; s_fmt = fmt;
    W(0x14, 0); W(0x10, 0);
    W(0x9C, FB_ADDR); W(0x9D, 512); W(0xD2, fmt);
    W(0x9E, ZB_ADDR); W(0x9F, 512);
    W(0xD4, 0); W(0xD5, 271u << 10 | 479u);
    for (uint32_t c = 0x17; c <= 0x28; c++) W(c, 0);        /* every enable off */
    W(0xD3, 0); W(0xE7, 0); W(0xE8, 0); W(0xE9, 0);
    W(0xD6, 0); W(0xD7, 0xFFFF);
    W(0x50, 1);
    W(0xC2, 0); W(0xC3, 3); W(0xC6, 0); W(0xC7, 0x0101); W(0xC8, 0); W(0xC9, 0); W(0xCA, 0);
    W(0xA0, TEXEL); W(0xA8, (TEXEL >> 24) << 16 | 64u); W(0xB8, 6u << 8 | 6u);
    W(0x12, 3u | 7u << 2 | 3u << 7 | 1u << 23);
    W(0x01, VERTS - LIST1);
}
static void sprite(float u0, float v0, float u1, float v1, uint32_t rgba, float x0, float y0, float x1, float y1, float z) {
    V(u0, v0, rgba, x0, y0, z); V(u1, v1, rgba, x1, y1, z);
    prim(6, 2);
}
/* The 480 x 272 screen as a grid of cells x rows flat rectangles; the k-th one. */
static void tile(int k, int across, int down, uint32_t rgba, float z) {
    const float w = 480.0f / (float)across, h = 272.0f / (float)down;
    const float x = (float)(k % across) * w, y = (float)(k / across % down) * h;
    sprite(0, 0, 0, 0, rgba, x, y, x + w, y + h, z);
}

/* Guest pixel <-> the RGBA8 image, by bit replication and truncation as ge.c does. */
static uint32_t up(uint32_t v, int n) { v <<= 8 - n; return v | v >> n | (n < 4 ? v >> 2 * n : 0u); }
static uint32_t unpack(uint32_t p, uint32_t fmt) {
    if (fmt == 3) return p;
    if (fmt == 0) return up(p & 31u, 5) | up(p >> 5 & 63u, 6) << 8 | up(p >> 11 & 31u, 5) << 16 | 0xFF000000u;
    if (fmt == 1) return up(p & 31u, 5) | up(p >> 5 & 31u, 5) << 8 | up(p >> 10 & 31u, 5) << 16 | (p >> 15 ? 0xFF000000u : 0u);
    return up(p & 15u, 4) | up(p >> 4 & 15u, 4) << 8 | up(p >> 8 & 15u, 4) << 16 | up(p >> 12, 4) << 24;
}
static uint32_t guest_px(int x, int y) {
    uint32_t v = 0;
    if (s_fmt == 3) memcpy(&v, SR_HOST(FB_ADDR + (uint32_t)(y * FB_W + x) * 4u), 4);
    else { uint16_t h; memcpy(&h, SR_HOST(FB_ADDR + (uint32_t)(y * FB_W + x) * 2u), 2); v = h; }
    return v;
}
static void seed(uint32_t salt) {
    s_rng = 0x9E3779B9u ^ salt;
    for (uint32_t i = 0; i < FB_W * FB_H * 4u; i += 4) { uint32_t v = rnd(); memcpy(SR_HOST(FB_ADDR + i), &v, 4); }
    for (uint32_t i = 0; i < FB_W * FB_H * 2u; i += 4) { uint32_t v = rnd(); memcpy(SR_HOST(ZB_ADDR + i), &v, 4); }
    ge_zbuf_invalidate_guest_span(ZB_ADDR, FB_W * FB_H * 2u);
}

static uint32_t s_px[FB_W * FB_H], s_want[FB_W * FB_H], s_wantz[FB_W * FB_H], s_got[FB_W * FB_H], s_before[FB_W * FB_H];
static uint16_t s_z[FB_W * FB_H];

static void read_depth(uint32_t *out) {
    glBindFramebuffer(GE_GL_FRAMEBUFFER, s_fbo_pack);
    glDisable(GE_GL_DEPTH_TEST); glDisable(GE_GL_CULL_FACE); glDisable(GE_GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glActiveTexture(GE_GL_TEXTURE0);
    glBindTexture(GE_GL_TEXTURE_2D, s_dep);
    glUseProgram(s_pack);
    glDrawArrays(GE_GL_TRIANGLES, 0, 3);
    glUseProgram(s_prog);
    glReadPixels(0, 0, FB_W, FB_H, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE, out);
    glBindFramebuffer(GE_GL_FRAMEBUFFER, s_fbo);
    for (int i = 0; i < FB_W * FB_H; i++) out[i] &= 0xFFFFu;
}
static void load_target(void) {
    for (int y = 0; y < FB_H; y++) for (int x = 0; x < FB_W; x++) s_px[y * FB_W + x] = unpack(guest_px(x, y), s_fmt);
    const uint16_t *z = ge_zbuf_ptr();      /* guest depth is not stored row by row: ge.c reads it */
    if (z) memcpy(s_z, z, sizeof s_z);
    glActiveTexture(GE_GL_TEXTURE0);
    glBindTexture(GE_GL_TEXTURE_2D, s_col);
    glTexImage2D(GE_GL_TEXTURE_2D, 0, GE_GL_RGBA8, FB_W, FB_H, 0, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE, s_px);
    glBindTexture(GE_GL_TEXTURE_2D, s_dep);
    glTexImage2D(GE_GL_TEXTURE_2D, 0, GE_GL_DEPTH_COMPONENT16, FB_W, FB_H, 0, GE_GL_DEPTH_COMPONENT, GE_GL_UNSIGNED_SHORT, s_z);
}
static void run_list(void) {
    if (ge_run_list(LIST1, 0) != 0) { printf("FAIL the list did not end\n"); s_fail++; }
}

/* Draws the list twice from one seeded target, by ge.c and by GL, and prints how many pixels the
 * list changed (a cell that draws nothing proves nothing), the largest difference of a colour
 * channel and how many pixels differ, and the same two for the depth values. */
static void cell(const char *api, const char *name, uint32_t salt) {
    W(0x0C, 0);
    seed(salt);
    for (int i = 0; i < FB_W * FB_H; i++) s_before[i] = guest_px(i % FB_W, i / FB_W);
    ge_set_gpu_hooks(NULL);
    run_list();
    for (int i = 0; i < FB_W * FB_H; i++) s_want[i] = unpack(guest_px(i % FB_W, i / FB_W), s_fmt);
    const uint16_t *z = ge_zbuf_ptr();
    for (int i = 0; i < FB_W * FB_H; i++) s_wantz[i] = z ? z[i] : 0x10000u;
    seed(salt);
    load_target();
    GeGpuHooks h;
    memset(&h, 0, sizeof h);
    h.tri = hook_tri; h.sprite = hook_sprite; h.line = hook_declines;
    ge_set_gpu_hooks(&h);
    s_taken = 0;
    run_list();
    ge_set_gpu_hooks(NULL);
    glReadPixels(0, 0, FB_W, FB_H, GE_GL_RGBA, GE_GL_UNSIGNED_BYTE, s_got);
    long changed = 0, differ = 0, zdiffer = 0;
    int most = 0, zmost = 0, first = -1;
    for (int i = 0; i < FB_W * FB_H; i++) {
        if (s_want[i] != unpack(s_before[i], s_fmt)) changed++;
        int d = 0;
        for (int c = 0; c < (s_fmt ? 32 : 24); c += 8) {         /* a 5650 pixel has no alpha */
            const int e = abs((int)(s_want[i] >> c & 0xFFu) - (int)(s_got[i] >> c & 0xFFu));
            if (e > d) d = e;
        }
        if (d) { differ++; if (first < 0) first = i; }
        if (d > most) most = d;
    }
    read_depth(s_got);
    for (int i = 0; i < FB_W * FB_H; i++) {
        const int e = abs((int)s_wantz[i] - (int)s_got[i]);
        if (e) zdiffer++;
        if (e > zmost) zmost = e;
    }
    const unsigned err = glGetError();
    printf("GECELL %s %s prims=%lu changed=%ld max=%d differ=%ld zmax=%d zdiffer=%ld glerr=%u\n", api, name, s_taken,
           changed, most, differ, zmost, zdiffer, err);
    if (first >= 0) printf("GEDIFF %s %s first at (%d,%d)\n", api, name, first % FB_W, first / FB_W);
}
static const char *const k_fmt[4] = { "5650", "5551", "4444", "8888" };

static void put_texels(void) {
    for (uint32_t i = 0; i < 64u * 64u; i++) { uint32_t v = rnd(); memcpy(SR_HOST(TEXEL + i * 4u), &v, 4); }
}
static void mat(uint32_t num, uint32_t data, const float *m, int n) { W(num, 0); for (int i = 0; i < n; i++) W(data, f24(m[i])); }

/* Transform mode: identity world and view, a projection with w = -z, the usual viewport. */
static void transform_mode(void) {
    static const float id[12] = { 1,0,0, 0,1,0, 0,0,1, 0,0,0 };
    static const float pr[16] = { 1,0,0,0, 0,1.7f,0,0, 0,0,-1.2f,-1, 0,0,-2.2f,0 };
    mat(0x3A, 0x3B, id, 12); mat(0x3C, 0x3D, id, 12); mat(0x3E, 0x3F, pr, 16);
    W(0x42, f24(240.0f)); W(0x43, f24(-136.0f)); W(0x44, f24(-32767.5f));
    W(0x45, f24(2048.0f)); W(0x46, f24(2048.0f)); W(0x47, f24(32767.5f));
    W(0x4C, (2048u - 240u) << 4); W(0x4D, (2048u - 136u) << 4);
    W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, 0); W(0x4B, 0);
    W(0x12, 3u | 7u << 2 | 3u << 7);
}
static void model_tris(int n) {
    for (int i = 0; i < n; i++) {
        const float cx = (float)(i % 6) * 0.8f - 2.0f, cy = (float)(i / 6) * 0.9f - 0.9f;
        for (int k = 0; k < 3; k++)
            V((float)(rnd() & 255u) / 64.0f, (float)(rnd() & 255u) / 64.0f, rnd() | 0xFF000000u,
              cx + (k == 1 ? 1.1f : 0.0f), cy + (k == 2 ? 1.2f : 0.0f), -2.0f - (float)(rnd() & 1023u) / 256.0f);
        prim(3, 3);
    }
}

/* Triangles whose 1/w differs from corner to corner, on a texture of four levels, each one grey:
 * every pixel shows the level of detail its span took. The widest are drawn first, the narrow ones,
 * whose spans begin at a left edge, on top. The corners' sixteenths are odd and even, even and odd,
 * and both odd: then no edge passes through a pixel's centre. With `outside` a quarter reach left of
 * the target and a quarter above it, so the box holds negative positions. */
static void lod_tris(uint32_t mode, uint32_t filter, uint32_t left, int outside) {
    begin(3); transform_mode(); W(0x1E, 1); W(0xC9, 0x103); W(0xC7, 0); W(0x50, 0); W(0xD4, left);
    for (uint32_t l = 0; l < 4u; l++) {
        const uint32_t at = TEXEL + l * 0x4000u, grey = 0xFF000000u | (0x3C3C3Cu * l + 0x101010u);
        for (uint32_t i = 0; i < 4096u >> 2u * l; i++) memcpy(SR_HOST(at + i * 4u), &grey, 4);
        W(0xA0 + l, at & 0xFFFFFFu); W(0xA8 + l, (at >> 24) << 16 | 64u >> l); W(0xB8 + l, (6u - l) << 8 | (6u - l));
    }
    W(0xC2, 3u << 16); W(0xC6, filter); W(0xC8, mode); W(0xD0, f24(0.75f));
    s_rng = 28u;
    for (int i = 0; i < 240; i++) {
        const uint32_t wide = i < 40 ? 300u : i < 100 ? 40u : 7u, at = rnd(), up = rnd();
        const float cx = outside && i % 4 == 0 ? -(float)(at % wide) : (float)(at % (480u - wide));
        const float cy = outside && i % 4 == 1 ? -(float)(up % 100u) : (float)(up % 152u);
        for (int k = 0; k < 3; k++) {
            const uint32_t h = rnd() % (wide * 8u) * 2u + (k != 1), v16 = rnd() % 960u * 2u + (k != 0);
            const float x = cx + (float)h / 16.0f, y = cy + (float)v16 / 16.0f;
            const float w = 1.4f + (float)(rnd() % 2401u) / 1000.0f;
            const float u = (float)(rnd() & 255u) / 32.0f, v = (float)(rnd() & 255u) / 32.0f;
            V(u, v, ~0u, (x - 240.0f) / 240.0f * w, (136.0f - y) / (136.0f * 1.7f) * w, -w);
        }
        prim(3, 3);
    }
}

/* Every 16-bit depth, one pixel each, through the vertex shader, the clip space and the D16 image. */
static void every_depth(const char *api) {
    begin(3); W(0x23, 1); W(0xDE, 1); W(0x0C, 0);
    run_list();                         /* sets the state: depth test always, depth writes on */
    GlVert *v = (GlVert *)malloc(65536u * 6u * sizeof *v);
    if (!v) { printf("FAIL %s: vertex memory\n", api); s_fail++; return; }
    for (int z = 0; z < 65536; z++) for (int k = 0; k < 6; k++) {
        static const uint8_t cx[6] = { 0, 1, 0, 1, 1, 0 }, cy[6] = { 0, 0, 1, 0, 1, 1 };
        v[z * 6 + k] = (GlVert){ (float)((z & 255) + cx[k]), (float)((z >> 8) + cy[k]), (float)z, 1, 0, 0, 1, 0, { 1, 1, 0, 0 } };
    }
    draw(v, 65536 * 6, 0, 1);
    free(v);
    read_depth(s_got);
    long bad = 0;
    for (int z = 0; z < 65536; z++) if (s_got[(z >> 8) * FB_W + (z & 255)] != (uint32_t)z) bad++;
    printf("GEDEPTH %s values=65536 bad=%ld glerr=%u\n", api, bad, glGetError());
}

static void all_cells(const char *api) {
    char name[64];
    for (uint32_t f = 0; f < 4; f++) {
        /* coverage: flat triangles on the 1/16 grid, a third of their corners on pixel centres. They
         * stay inside the target: GL may clip one that leaves it, and the clipped edge can then
         * miss a pixel centre that lies exactly on it. */
        begin(f); W(0x50, 0); s_rng = 77u + f;
        for (int i = 0; i < 300; i++) {
            const float cx = (float)(rnd() % 440u), cy = (float)(rnd() % 210u);
            for (int k = 0; k < 3; k++) {
                float x = (float)(rnd() % 960u) / 16.0f, y = (float)(rnd() % 960u) / 16.0f;
                if (rnd() % 3u == 0u) { x = floorf(x) + 0.5f; y = floorf(y) + 0.5f; }
                V(0, 0, rnd(), cx + x, cy + y, 0);
            }
        }
        for (int i = 0; i < 300; i++) prim(3, 3);
        snprintf(name, sizeof name, "coverage-%s", k_fmt[f]); cell(api, name, 1u + f);

        begin(f); W(0x9B, 0); W(0x1D, 1); W(0x50, 0); s_rng = 99u;
        for (int i = 0; i < 80; i++) {
            const float cx = (float)(i % 16) * 28.0f, cy = (float)(i / 16) * 50.0f;
            for (int k = 0; k < 3; k++) V(0, 0, rnd(), cx + (float)(rnd() % 400u) / 16.0f, cy + (float)(rnd() % 700u) / 16.0f, 0);
            if (i == 40) W(0x9B, 1);
            prim(3, 3);
        }
        snprintf(name, sizeof name, "cull-%s", k_fmt[f]); cell(api, name, 2u + f);

        begin(f); W(0x21, 1); s_rng = 5u + f;           /* every factor pair and equation */
        for (int k = 0; k < 968; k++) {
            W(0xE0, rnd()); W(0xE1, rnd());
            W(0xDF, (uint32_t)(k % 11) | (uint32_t)(k / 11 % 11) << 4 | (uint32_t)(k / 121) << 8);
            tile(k, 44, 22, rnd(), 0);
        }
        snprintf(name, sizeof name, "blend-%s", k_fmt[f]); cell(api, name, 3u + f);

        begin(f); W(0x21, 1); W(0xDF, 2u | 3u << 4); s_rng = 6u + f;   /* overlapping: order matters */
        for (int k = 0; k < 60; k++) {
            const float x = (float)(rnd() % 300u), y = (float)(rnd() % 160u);
            sprite(0, 0, 0, 0, rnd(), x, y, x + 150.0f, y + 90.0f, 0);
        }
        snprintf(name, sizeof name, "overlap-%s", k_fmt[f]); cell(api, name, 4u + f);

        begin(f); W(0x28, 1); s_rng = 7u + f;
        for (int k = 0; k < 64; k++) { W(0xE6, (uint32_t)k & 15u); tile(k, 16, 4, rnd(), 0); }
        snprintf(name, sizeof name, "logic-%s", k_fmt[f]); cell(api, name, 5u + f);

        begin(f); W(0x24, 1); s_rng = 8u + f;           /* 8 tests x 6 pass ops x 6 fail ops */
        for (int k = 0; k < 288; k++) {
            W(0xDC, (uint32_t)(k & 7) | (rnd() & 0xFFFF00u));
            W(0xDD, (uint32_t)(k / 8 % 6) << 16 | (uint32_t)(k / 48));
            W(0xE9, (k & 3) ? 0u : rnd() & 0xFFu);
            tile(k, 24, 12, rnd(), 0);
        }
        snprintf(name, sizeof name, "stencil-%s", k_fmt[f]); cell(api, name, 6u + f);

        begin(f); W(0x20, 1); s_rng = 9u + f;
        for (uint32_t r = 0; r < 4; r++) W(0xE2 + r, rnd() & 0xFFFFu);
        for (int k = 0; k < 64; k++) { if (k == 32) { W(0x21, 1); W(0xDF, 2u | 3u << 4); } tile(k, 16, 4, rnd(), 0); }
        snprintf(name, sizeof name, "dither-%s", k_fmt[f]); cell(api, name, 7u + f);

        begin(f); W(0x22, 1); s_rng = 10u + f;
        for (int k = 0; k < 256; k++) { W(0xDB, (uint32_t)(k & 7) | (rnd() & 0xFFFF00u)); tile(k, 32, 8, rnd(), 0); }
        snprintf(name, sizeof name, "alpha-test-%s", k_fmt[f]); cell(api, name, 8u + f);

        begin(f); W(0x1E, 1); W(0xC9, 0x103); s_rng = 11u; put_texels();     /* replace, nearest, 1:1 and 3x */
        sprite(0, 0, 64, 64, ~0u, 10, 10, 74, 74, 0); sprite(0, 0, 64, 64, ~0u, 80, 10, 272, 202, 0);
        sprite(64, 0, 0, 64, ~0u, 280.5f, 20.25f, 344.5f, 84.25f, 0);
        snprintf(name, sizeof name, "texture-nearest-%s", k_fmt[f]); cell(api, name, 9u + f);

        begin(f); W(0xD3, 0x701); tile(0, 1, 1, 0x80402010u, 4660.0f);
        W(0xD3, 0x201); tile(1, 2, 2, 0x55AA55AAu, 0); W(0xD3, 0x401); tile(2, 2, 2, 0, 777.0f);
        snprintf(name, sizeof name, "clear-%s", k_fmt[f]); cell(api, name, 10u + f);
    }
    begin(3); W(0x50, 0); s_rng = 21u;      /* small whole-pixel slopes: many centres lie exactly on an edge */
    for (int i = 0; i < 160; i++) {
        const float cx = (float)(i % 20) * 24.0f + 0.5f, cy = (float)(i / 20) * 34.0f + 0.5f;
        for (int k = 0; k < 3; k++) V(0, 0, rnd(), cx + (float)(rnd() % 6u) * 4.0f, cy + (float)(rnd() % 9u) * 4.0f, 0);
        prim(3, 3);
    }
    cell(api, "edge-ties-8888", 19u);
    begin(3); W(0x27, 1); W(0x1E, 1); W(0xC9, 3); s_rng = 12u; put_texels();
    for (int k = 0; k < 48; k++) {
        uint32_t t; memcpy(&t, SR_HOST(TEXEL + (rnd() & 4095u) * 4u), 4);
        W(0xD8, (uint32_t)k & 3u); W(0xD9, t); W(0xDA, (k & 4) ? 0xFFFFFFu : rnd());
        const float x = (float)(k % 8) * 58.0f, y = (float)(k / 8) * 45.0f;
        sprite(0, 0, 40, 40, ~0u, x, y, x + 40, y + 40, 0);
    }
    cell(api, "colour-test-8888", 20u);

    begin(3); W(0x23, 1); W(0x50, 0); s_rng = 13u;
    for (int k = 0; k < 256; k++) { W(0xDE, (uint32_t)k & 7u); W(0xE7, (uint32_t)(k >> 3) & 1u); tile(k * 5, 32, 8, rnd(), (float)(rnd() & 0xFFFFu)); }
    cell(api, "depth-test-8888", 21u);

    begin(3); W(0x23, 1); W(0xDE, 1); s_rng = 14u;        /* sloped depth, written everywhere */
    for (int k = 0; k < 40; k++) {
        const float x = (float)(k % 8) * 60.0f, y = (float)(k / 8) * 54.0f;
        V(0, 0, rnd(), x, y, (float)(rnd() & 0xFFFFu)); V(0, 0, rnd(), x + 60, y, (float)(rnd() & 0xFFFFu));
        V(0, 0, rnd(), x, y + 54, (float)(rnd() & 0xFFFFu));
        prim(3, 3);
    }
    cell(api, "depth-slope-8888", 22u);

    every_depth(api);

    begin(3); s_rng = 15u;
    for (int k = 0; k < 24; k++) { const float x = (float)(k % 8) * 60.0f, y = (float)(k / 8) * 90.0f;
        V(0, 0, rnd(), x, y, 0); V(0, 0, rnd(), x + 60, y + 3, 0); V(0, 0, rnd(), x + 5, y + 90, 0); prim(3, 3); }
    cell(api, "gouraud-8888", 24u);

    for (int tf = 0; tf < 5; tf++) {
        begin(3); W(0x1E, 1); s_rng = 16u; put_texels(); W(0xCA, 0x3377CC);
        for (int k = 0; k < 4; k++) { W(0xC9, (uint32_t)tf | (k & 1 ? 0x100u : 0u) | (k & 2 ? 0x10000u : 0u));
            sprite(0, 0, 64, 64, rnd(), (float)k * 100.0f, 20, (float)k * 100.0f + 64, 84, 0); }
        snprintf(name, sizeof name, "texfunc%d-8888", tf); cell(api, name, 25u);
    }
    begin(3); W(0x1E, 1); W(0xC9, 0x103); W(0xC6, 0x0101); s_rng = 17u; put_texels();
    sprite(0, 0, 64, 64, ~0u, 10, 10, 266, 266, 0); sprite(3, 5, 61, 60, ~0u, 270, 10, 470, 200, 0);
    cell(api, "texture-linear-8888", 26u);

    /* #6244, ge-texel-edges. The wider and reversed mappings check agreement only. */
    begin(3); W(0x1E, 1); W(0xC9, 0x103); W(0xC7, 0); s_rng = 23u; put_texels();
    sprite(255.25f, 0, 511.25f, 8, ~0u, 0, 0, 512, 8, 0);
    sprite(0, 511.25f, 8, 255.25f, ~0u, 512, 8, 0, 16, 0);
    sprite(510.5f, 0, 511.5f, 8, ~0u, 0, 16, 511, 24, 0);
    sprite(426.25f, 0, 511.25f, 8, ~0u, 0, 24, 510, 32, 0);
    sprite(0, 0, 8, 8, ~0u, 0, 32.5f, 12, 44.5f, 0);
    sprite(254.75f, 0, 510.75f, 8, ~0u, 0, 48, 512, 56, 0);
    sprite(255.75f, 0, 511.75f, 8, ~0u, 0, 56, 512, 64, 0);
    cell(api, "sprite-edges-8888", 26u);
    begin(3); W(0x1E, 1); W(0xC9, 0x103); W(0xC6, 0x101); s_rng = 24u; put_texels();
    sprite(16, 0, 8, 8, ~0u, 0.25f, 0, 12.25f, 12, 0);
    sprite(0, 8, 8, 16, ~0u, 12.25f, 12, 0.25f, 24, 0);
    sprite(8, 0, 9, 8, ~0u, 0, 24, 511, 32, 0);
    sprite(9, 0, 8, 8, ~0u, 0, 32, 511, 40, 0);
    W(0xC7, 0);
    sprite(4096, 0, 4097, 8, ~0u, 0, 40, 511, 48, 0);
    cell(api, "sprite-weights-8888", 26u);
    begin(3); W(0x1E, 1); W(0xC9, 0x103); s_rng = 25u; put_texels();
    for (int i = 0; i < 4; i++)
        V(i & 1 ? 16 : 8, i & 2 ? 16 : 8, ~0u, i & 1 ? 20.25f : 8.25f, i & 2 ? 20 : 8, 0);
    prim(4, 4);
    cell(api, "picture-edges-8888", 26u);

    begin(3); transform_mode(); s_rng = 18u; W(0x23, 1); W(0xDE, 1); model_tris(24);
    cell(api, "transform-gouraud-depth-8888", 27u);
    begin(3); transform_mode(); s_rng = 18u; W(0x23, 1); W(0xDE, 1); W(0xD6, 20000); W(0xD7, 60000); W(0x50, 0); model_tris(24);
    cell(api, "transform-depth-range-8888", 27u);
    begin(3); transform_mode(); s_rng = 18u; W(0x1F, 1); W(0xCD, f24(6.0f)); W(0xCE, f24(0.25f)); W(0xCF, 0x4080C0); W(0x50, 0); model_tris(24);
    cell(api, "transform-fog-8888", 27u);
    begin(3); s_rng = 18u; put_texels(); transform_mode(); W(0x1E, 1); W(0xC9, 0x103); W(0xC7, 0); model_tris(24);
    cell(api, "transform-perspective-texture-8888", 27u);
    lod_tris(0, 4, 0, 1);               /* automatic, nearest level */
    cell(api, "transform-lod-auto-8888", 28u);
    lod_tris(2, 6, 203, 0);             /* slope, between levels; the scissor cuts spans at column 203 */
    cell(api, "transform-lod-slope-8888", 28u);
}

static char *slurp(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    char *b = (char *)calloc(1u << 20, 1);
    if (b) b[fread(b, 1, (1u << 20) - 1u, f)] = 0;
    fclose(f);
    return b;
}

/* argv: for each API, its name and its four shader files. */
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) return 2;
    g_mem = arena + 0x08000000u;
    if (!SDL_Init(SDL_INIT_VIDEO)) { printf("NOCONTEXT sdl: %s\n", SDL_GetError()); return 77; }
    int ran = 0;
    for (int a = 1; a + 4 < argc; a += 5) {
        const int es = strcmp(argv[a], "gles-3.0") == 0;
        SDL_GL_ResetAttributes();
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, es ? SDL_GL_CONTEXT_PROFILE_ES : SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, es ? 0 : 3);
        SDL_Window *w = SDL_CreateWindow("ge-on-gl", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
        SDL_GLContext ctx = w ? SDL_GL_CreateContext(w) : NULL;
        if (!ctx) { printf("NOCONTEXT %s: %s\n", argv[a], SDL_GetError()); if (w) SDL_DestroyWindow(w); continue; }
        char *src[4];
        for (int i = 0; i < 4; i++) src[i] = slurp(argv[a + 1 + i]);
        ran++;
        if (src[0] && src[1] && src[2] && src[3] && gl_setup(src[0], src[1], src[2], src[3])) {
            /* Not "API": hosted CI takes those lines as proof that the presenter ran. */
            printf("GEAPI %s version=[%s] renderer=[%s]\n", argv[a], (const char *)glGetString(GE_GL_VERSION), (const char *)glGetString(GE_GL_RENDERER));
            all_cells(argv[a]);
        } else { printf("FAIL %s setup\n", argv[a]); s_fail++; }
        for (int i = 0; i < 4; i++) free(src[i]);
        SDL_GL_DestroyContext(ctx);
        SDL_DestroyWindow(w);
    }
    SDL_Quit();
    free(arena);
    if (!ran) return 77;
    return s_fail ? 1 : 0;
}
'''

# Packs the D16 image into two bytes a pixel: glReadPixels returns no depth on OpenGL ES 3.0.
DEPTH_VERTEX = '''void main() { gl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0); }
'''
DEPTH_FRAGMENT = '''uniform sampler2D depth;
out vec4 colour;
void main() {
    int z = int(texelFetch(depth, ivec2(gl_FragCoord.xy), 0).r * 65535.0 + 0.5);
    colour = vec4(float(z & 255), float(z >> 8), 0.0, 255.0) / 255.0;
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


# What ge.c and the GE's shader on OpenGL may differ by, per cell: colour codes a channel, depth
# codes, and pixels that may differ at all (None: any). A cell not listed must match exactly. The
# shader works in floats where ge.c truncates an interpolated value or a product, on Vulkan too.
GE_CELL_BOUNDS: dict[str, tuple[int, int, int | None]] = {
    "depth-slope-8888": (1, 1, None),
    "gouraud-8888": (1, 0, None),
    "texfunc0-8888": (2, 0, None),
    "texfunc1-8888": (2, 0, None),
    "texfunc2-8888": (2, 0, None),
    "transform-gouraud-depth-8888": (1, 1, None),
    "transform-depth-range-8888": (0, 1, None),
    # where w differs too much for ge.c's integer planes, a coordinate a few ulps from a texel's edge takes
    # the texel beside it
    "transform-perspective-texture-8888": (255, 0, 8),
    # a driver may clip a triangle that leaves the target, and the moved edge takes or misses a pixel:
    # as many as ge_gpu_selftest.inc's mip-span cells allow on Vulkan
    "transform-lod-auto-8888": (255, 0, 8),
    # one step of 1/16 between two levels 60 apart, for one span of 4 pixels: where 1/w is a few ulps from a step
    # of the level (llvmpipe: 27.999987 of 28 at (400,161))
    "transform-lod-slope-8888": (4, 0, 4),
}
GE_CELLS = frozenset(
    [f"{name}-{fmt}" for fmt in ("5650", "5551", "4444", "8888")
     for name in ("coverage", "cull", "blend", "overlap", "logic", "stencil", "dither", "alpha-test",
                  "texture-nearest", "clear")]
    + ["edge-ties-8888", "colour-test-8888", "depth-test-8888", "texfunc3-8888", "texfunc4-8888",
       "sprite-edges-8888", "sprite-weights-8888", "picture-edges-8888",
       "texture-linear-8888", "transform-fog-8888"]
    + list(GE_CELL_BOUNDS))


def ge_harness_source() -> str:
    """The GE harness with the renderer's triangle and sprite preparation."""
    gpu = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
    harness = GE_SHADER_HARNESS
    for name in ("tri_lod_box", "tri_uvq", "sprite_left", "sprite_planes"):
        found = re.findall(rf"^static void {name}\(.*?^\}}\n", gpu, re.MULTILINE | re.DOTALL)
        if len(found) != 1:
            raise AssertionError(f"ge_gpu.c has {len(found)} definitions of {name}, not 1")
        harness = harness.replace(f"@{name.upper()}@\n", found[0])
    return GE_SHADER_PRELUDE + harness


def ge_harness_env(environ: Mapping[str, str], windows: bool) -> dict[str, str]:
    """The environment the GE harness runs in, from the caller's.

    ge.c reads SR_* settings that change what it draws, so none of the caller's reach it. SDL's
    offscreen driver needs EGL device support and gave no OpenGL context on Windows: there the harness
    opens its hidden window through SDL's normal driver. Mesa's software driver compiles each shader with
    LLVM, and without LLVM's optimization passes (GALLIVM_PERF=nopt) the whole test takes a minute instead
    of over ten; no other driver reads the variable. The caller's own choice wins.
    """
    env = {key: value for key, value in environ.items() if not key.startswith("SR_")}
    if not windows:
        env.setdefault("SDL_VIDEO_DRIVER", "offscreen")
        env.setdefault("GALLIVM_PERF", "nopt")
    return env


class GeHarnessEnvTests(unittest.TestCase):
    def test_windows_keeps_sdls_normal_video_driver(self) -> None:
        caller = {"PATH": "p", "SR_PIXWHO": "1,1"}
        self.assertEqual(ge_harness_env(caller, windows=True), {"PATH": "p"})
        self.assertEqual(ge_harness_env(caller, windows=False),
                         {"PATH": "p", "SDL_VIDEO_DRIVER": "offscreen", "GALLIVM_PERF": "nopt"})
        chosen = {"SDL_VIDEO_DRIVER": "x11", "GALLIVM_PERF": "no_filter_hacks"}
        self.assertEqual(ge_harness_env(chosen, windows=False), chosen)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class GeShaderOnGlTests(unittest.TestCase):
    """The Vulkan renderer's own GE shader draws ge.c's pixels on OpenGL (#3493).

    Each cell runs one display list twice from the same seeded guest memory: through ge.c's
    software rasterizer, and through the renderer hooks (GeGpuHooks) into OpenGL with psp.vert and
    psp.frag as tools/shader_embed.py rewrites them. A primitive that reads its destination reads a
    snapshot taken just before it. The colour and depth images are then compared pixel by pixel.
    It is a proof of the route, not a renderer: the harness covers textures from RAM, mip levels only
    with a level of detail per fragment, whole-channel write masks, one target and render scale 1,
    and always blends in the shader.
    Hosted CI runs it on llvmpipe; docs/PLATFORM_PORTABILITY.md names the graphics card that ran it.
    """

    output = ""

    @classmethod
    def setUpClass(cls) -> None:
        assert CC is not None
        flags = _sdl3_flags()
        if isinstance(flags, str):
            raise unittest.SkipTest(flags)
        rt = ROOT / "src" / "rt"
        with tempfile.TemporaryDirectory(prefix="nk-ge-on-gl-") as tmp:
            harness = Path(tmp) / "ge_on_gl_harness.c"
            harness.write_text(ge_harness_source(), encoding="utf-8")
            exe = Path(tmp) / "ge_on_gl_harness.exe"
            build = subprocess.run(
                [CC, "-std=c11", "-O1", f"-I{rt}", "-DSR_SDL3VK", "-o", str(exe), str(harness),
                 *(str(rt / unit) for unit in ("ge.c", "ge_capture.c", "perf.c", "ace.c")), *flags, "-lm"],
                capture_output=True, text=True, timeout=600,
            )
            if build.returncode != 0:
                raise AssertionError(f"harness did not build:\n{build.stdout}{build.stderr}")
            argv = [str(exe)]
            for name, api in (("desktop-gl-3.3-core", "gl-3.3"), ("gles-3.0", "gles-3.0")):
                argv.append(name)
                sources = (shader_embed.gl_shader_source("vert", api), shader_embed.gl_shader_source("frag", api),
                           shader_embed.GL_PREAMBLES[api] + DEPTH_VERTEX,
                           shader_embed.GL_PREAMBLES[api] + DEPTH_FRAGMENT)
                for index, source in enumerate(sources):
                    path = Path(tmp) / f"{api}.{index}.glsl"
                    path.write_text(source, encoding="utf-8")
                    argv.append(str(path))
            run = subprocess.run(argv, capture_output=True, text=True, timeout=600, cwd=tmp,
                                 env=ge_harness_env(os.environ, windows=os.name == "nt"))
        cls.output = run.stdout + run.stderr
        if os.environ.get("NK_GL_PRESENT_LOG") == "1":
            print(cls.output, end="", flush=True)
        if run.returncode == SKIP_STATUS:
            raise unittest.SkipTest(f"no OpenGL context through SDL3 ({cls.output.strip()}); "
                                    "the GE shader test did not run, not a pass")
        if run.returncode != 0:
            raise AssertionError(f"the harness failed ({run.returncode}):\n{cls.output}")

    def _apis(self) -> set[str]:
        ran = set(re.findall(r"^GEAPI (\S+) ", self.output, re.MULTILINE))
        missing = set(re.findall(r"^NOCONTEXT (\S+):", self.output, re.MULTILINE))
        self.assertEqual(ran | missing, GL_APIS, self.output)
        self.assertTrue(ran, self.output)
        # Hosted CI's step reads only the presenter's APIs, so there a missing one fails here.
        if os.environ.get("NK_GL_PRESENT_LOG") == "1":
            self.assertEqual(ran, GL_APIS, f"hosted CI needs the GE cells on both APIs\n{self.output}")
        return ran

    def test_no_line_passes_for_the_presenters(self) -> None:
        self._apis()
        self.assertNotRegex(self.output, r"(?m)^API ")

    def test_every_cell_matches_the_software_renderer(self) -> None:
        cells: dict[str, dict[str, dict[str, int]]] = {}
        for api, name, rest in re.findall(r"^GECELL (\S+) (\S+) (.*)$", self.output, re.MULTILINE):
            cells.setdefault(api, {})[name] = {k: int(v) for k, v in (kv.split("=") for kv in rest.split())}
        self.assertEqual(set(cells), self._apis())
        for api, seen in cells.items():
            self.assertEqual(set(seen), GE_CELLS, api)
            for name, got in seen.items():
                with self.subTest(api=api, cell=name):
                    colour, depth, pixels = GE_CELL_BOUNDS.get(name, (0, 0, 0))
                    self.assertGreater(got["prims"], 0)
                    self.assertGreater(got["changed"], 0)
                    self.assertEqual(got["glerr"], 0)
                    self.assertLessEqual(got["max"], colour, got)
                    self.assertLessEqual(got["zmax"], depth, got)
                    if pixels is not None:
                        self.assertLessEqual(got["differ"], pixels, got)

    def test_every_depth_value_survives_the_clip_space(self) -> None:
        found = re.findall(r"^GEDEPTH (\S+) values=(\d+) bad=(\d+) glerr=(\d+)$", self.output, re.MULTILINE)
        self.assertEqual({api for api, *_ in found}, self._apis())
        for api, values, bad, err in found:
            with self.subTest(api=api):
                self.assertEqual((values, bad, err), ("65536", "0", "0"))


class GlPresentOutputTests(unittest.TestCase):
    def test_hosted_ci_refuses_ge_cells_on_one_api(self) -> None:
        harness = GeShaderOnGlTests("test_every_cell_matches_the_software_renderer")
        for ran, missing in (("desktop-gl-3.3-core", "gles-3.0"), ("gles-3.0", "desktop-gl-3.3-core")):
            harness.output = f"GEAPI {ran} version=[3.3] renderer=[synthetic]\nNOCONTEXT {missing}: synthetic\n"
            with self.subTest(missing=missing):
                with mock.patch.dict(os.environ, {"NK_GL_PRESENT_LOG": "1"}):
                    with self.assertRaisesRegex(AssertionError, "hosted CI needs the GE cells on both APIs"):
                        harness._apis()
                with mock.patch.dict(os.environ):
                    os.environ.pop("NK_GL_PRESENT_LOG", None)
                    self.assertEqual(harness._apis(), {ran})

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
