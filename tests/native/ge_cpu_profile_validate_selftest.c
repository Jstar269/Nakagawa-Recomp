// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// ge-cpu-profile-validate-selftest: ge_cpu_profile_validate() against counters produced
// by the production GE object.
//
// Every block expected to validate is written by ge.o itself: source-owned display lists
// run through ge_run_list() (the command walker, draw_prim, patch tessellation, block
// transfer and CLUT load) with the profiles switched through their environment variables
// and ge_cpu_profile_reset(), the way the replay and the runtime configure them.  This file
// changes counters only in copies made for fault injection.  It supplies guest memory, a
// deterministic monotonic clock (each read advances it, so every timed interval is
// non-empty and runs are reproducible), the runtime's diagnostic globals at their disabled
// values, and, for one scenario, a GPU backend stand-in registered through the real
// ge_set_gpu_hooks() seam.  Runtime entry points a GE list must not reach abort.
//
// Fault injection copies a production snapshot, applies one counter fault, and requires
// the failure mask to equal exactly the check(s) that fault breaks, so a fault cannot pass
// because an unrelated check fired.  Each relation, and each clause of a multi-clause
// relation, has a fault that breaks it alone.  The *_wraps faults are built so that a
// wrapping uint64_t sum would land back on the expected value; they fail only because
// those relations are compared exactly.
//
// The Makefile runs this twice, once with --strip-cache-disabled, because ge.c latches
// the strip-cache switch once per process.  The per-draw vertex cache case
// (test_ge_vertex_cache) compares the cache on and off within one process, through
// ge_vertex_cache_reload_env(); ge-vertex-cache-mutants requires it to kill five broken caches.
//
// The file also holds tests of other GE seams on the same object.  The last of them is the
// render-state motion tap (#2081, test_ge_motion_tap): a list drawn with no listener, with one
// and with none again leaves byte-identical VRAM, depth, GE state, counters and GE clock, and
// the listener's store rebuilds the vertices ge.c handed over, bit for bit.
//
// `--bench ROUNDS` is not a test.  It times the same production GE object on two source-owned
// workloads with the flight recorder compiled in but disarmed, or compiled out when the
// build passes -USR_FLIGHT_RECORDER_LINKED, and prints one line per workload plus a
// framebuffer hash so two builds can be compared (the ge-flight-overhead target, #320).

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* setenv/unsetenv under a strict -std */
#endif

#include "recomp.h"
#include "debug.h"
#include "ge_capture.h"
#include "state_direct.h"
#include "perf.h"
#include "ge_shared.h"
#include "motion_tap.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32_t ge_run_list(uint32_t addr, int resume);

/* ---- Runtime state at its disabled values, and entry points that must stay cold ---- */

uint8_t *g_mem;
CpuState *s_cpu;
uint32_t g_sr_debug;
int g_sr_heap_watch_storage;
int g_sr_metadata_watch;
int g_sr_last_writer_enabled_storage;
int g_sr_mem_watch_count_storage;
atomic_uint_least32_t g_sr_store_armed;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
uint32_t g_sr_store_context_pc_storage;
unsigned g_sr_store_context_count;
unsigned g_sr_store_context_limit;
uint32_t g_sr_mem_watch_context_pc;
unsigned g_sr_mem_watch_context_limit;
unsigned g_sr_mem_watch_context_count;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset;
unsigned g_sr_store_context_mem_words;

static void unexpected(const char *what, uint32_t addr) {
    fprintf(stderr, "ge_cpu_profile_validate_selftest: unexpected runtime call %s addr=0x%08" PRIx32
            " (the lists stay in range with every watch disabled)\n", what, addr);
    fflush(stderr);
    abort();
}

void sr_oor(uint32_t a, uint32_t v, int store) {
    (void)v; (void)store;
    unexpected("sr_oor", a);
}
void sr_heap_note_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)width; (void)value; (void)pc;
    unexpected("sr_heap_note_write", addr);
}
void sr_heap_note_bulk_write(uint32_t addr, uint32_t width, uint32_t pc) {
    (void)width; (void)pc;
    unexpected("sr_heap_note_bulk_write", addr);
}
static uint32_t s_clear_watch_addr;
static uint32_t s_clear_watch_value;
static unsigned s_clear_watch_writes;

void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)pc;
    if (s_clear_watch_addr && width == 4u &&
        addr >= s_clear_watch_addr && addr < s_clear_watch_addr + 2u * 512u * 4u) {
        if (addr == s_clear_watch_addr) s_clear_watch_value = value;
        s_clear_watch_writes++;
        return;
    }
    unexpected("sr_note_mem_write", addr);
}
int sr_find_last_writer(uint32_t addr, uint32_t width, uint32_t *write_addr,
                        uint32_t *write_width, uint32_t *value, uint32_t *pc) {
    (void)width; (void)write_addr; (void)write_width; (void)value; (void)pc;
    unexpected("sr_find_last_writer", addr);
    return 0;
}
void sr_add_mem_watch(uint32_t start, uint32_t end, const char *label) {
    (void)end; (void)label;
    unexpected("sr_add_mem_watch", start);
}
uint32_t sr_get_ge_status(void) {
    unexpected("sr_get_ge_status", 0u);
    return 0u;
}

/* Deterministic monotonic clock: each read advances 7 ns. */
static uint64_t s_clock_ns = 1000000u;
uint64_t SDL_GetTicksNS(void) {
    s_clock_ns += 7u;
    return s_clock_ns;
}

static void env_set(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

/* ---- Source-owned display lists ---- */

#define LIST_MAIN     0x08100000u
#define LIST_SUB      0x08108000u
#define LIST_EMPTY    0x0810C000u
#define LIST_BAD_CLUT 0x0810E000u
#define LIST_VRAM_DEPTH 0x08110000u
#define LIST_VRAM_CPU_WRITE 0x08112000u
#define LIST_VRAM_AMBIGUOUS 0x08114000u
#define LIST_IMMEDIATE 0x0811E000u
#define LIST_IMMEDIATE_STREAM 0x0811F000u
#define VERTS         0x08200000u
#define INDICES       0x08280000u
#define CLUT_SRC      0x08290000u
#define VRAM_TEST_VERTS 0x08300000u

/* col 8888, float normal, float position: 4 + 12 + 12 = 28 bytes per vertex. */
#define VT_TRANSFORM ((7u << 2) | (3u << 5) | (3u << 7))
#define VT_THROUGH   (VT_TRANSFORM | (1u << 23))
#define VT_INDEX8    (1u << 11)
#define VT_INDEX16   (2u << 11)
#define VSTRIDE      28u

/* View-space depths under the perspective projection below (near 1, far 100). */
#define FRONT  (-5.0f) /* w = 5: in front of the near plane */
#define BEHIND (1.0f)  /* w = -1: behind the camera */

static uint32_t s_pc;
static uint32_t s_vtx = VERTS;
static void expect(int ok, const char *scenario, const char *what);

static void W(uint32_t cmd, uint32_t data) {
    uint32_t word = (cmd << 24) | (data & 0xFFFFFFu);
    memcpy(SR_HOST(s_pc), &word, 4);
    s_pc += 4;
}

static uint32_t f24(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u >> 8;
}

static uint32_t vtx(float x, float y, float z) {
    uint32_t addr = s_vtx;
    uint32_t color = 0xFF80C040u;
    float normal[3] = { 0.0f, 0.0f, 1.0f };
    float pos[3] = { x, y, z };
    memcpy(SR_HOST(addr), &color, 4);
    memcpy(SR_HOST(addr + 4u), normal, sizeof normal);
    memcpy(SR_HOST(addr + 16u), pos, sizeof pos);
    s_vtx += VSTRIDE;
    return addr;
}

static void prim(uint32_t type, uint32_t count, uint32_t vaddr) {
    W(0x01, vaddr);                 /* VADDR (BASE supplies 0x08000000) */
    W(0x04, (type << 16) | count);  /* PRIM */
}

static void matrix(uint32_t select, uint32_t data, const float *m, int n) {
    W(select, 0);
    for (int i = 0; i < n; i++) W(data, f24(m[i]));
}

static void emit_setup(void) {
    static const float identity43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    /* Column-major perspective: w = -z, near 1, far 100. */
    static const float perspective[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, -101.0f / 99.0f, -1,
        0, 0, -200.0f / 99.0f, 0,
    };
    W(0x10, 0x080000);              /* BASE: upper address bits 0x08000000 */
    W(0x13, 0);                     /* OFFSETADDR */
    W(0x9C, 0x044000);              /* FRAMEBUFPTR -> 0x04044000 */
    W(0x9D, 512);                   /* FRAMEBUFWIDTH */
    W(0xD2, 3);                     /* PIXFORMAT 8888 */
    W(0xD4, 0);                     /* SCISSOR1 */
    W(0xD5, (271u << 10) | 479u);   /* SCISSOR2 */
    W(0x1E, 0);                     /* TEXTUREMAPENABLE */
    W(0x23, 0);                     /* ZTESTENABLE */
    W(0x1C, 1);                     /* CLIPENABLE: near-plane clipping instead of z drops */
    W(0x17, 0);                     /* LIGHTINGENABLE */
    W(0x42, f24(240.0f)); W(0x43, f24(-136.0f)); W(0x44, f24(1000.0f));
    W(0x45, f24(240.0f)); W(0x46, f24(136.0f)); W(0x47, f24(30000.0f));
    W(0x4C, 0); W(0x4D, 0);         /* OFFSETX/Y */
    matrix(0x3A, 0x3B, identity43, 12);   /* WORLD */
    matrix(0x3C, 0x3D, identity43, 12);   /* VIEW */
    matrix(0x3E, 0x3F, perspective, 16);  /* PROJ */
}

static void build_lists(void) {
    /* Transform-mode geometry. */
    uint32_t tris = vtx(-0.4f, -0.4f, FRONT);           /* triangle drawn */
    vtx(0.4f, -0.4f, FRONT); vtx(0.0f, 0.4f, FRONT);
    vtx(-0.4f, -0.4f, FRONT); vtx(0.4f, -0.4f, FRONT);   /* crosses the near plane */
    vtx(0.0f, 0.4f, BEHIND);
    vtx(-0.4f, -0.4f, BEHIND); vtx(0.4f, -0.4f, BEHIND); /* wholly behind the camera */
    vtx(0.0f, 0.4f, BEHIND);
    vtx(-15.0f, -0.4f, FRONT); vtx(0.4f, -0.4f, FRONT);  /* leaves the screen grid */
    vtx(0.0f, 0.4f, FRONT);
    vtx(0.2f, 0.2f, FRONT);                              /* leftover: no triangle */
    uint32_t strip = vtx(-0.4f, -0.4f, FRONT);
    vtx(-0.4f, 0.4f, FRONT); vtx(0.0f, -0.4f, FRONT); vtx(0.0f, 0.4f, BEHIND);
    vtx(0.4f, -0.4f, FRONT); vtx(0.4f, 0.4f, FRONT);
    uint32_t fan = vtx(0.0f, 0.0f, FRONT);
    vtx(-0.4f, -0.4f, FRONT); vtx(0.4f, -0.4f, FRONT); vtx(0.4f, 0.4f, BEHIND);
    vtx(-0.4f, 0.4f, FRONT);
    uint32_t points = vtx(-0.2f, -0.2f, FRONT);
    vtx(0.2f, 0.2f, BEHIND); vtx(-15.0f, 0.0f, FRONT); vtx(0.2f, -0.2f, FRONT);
    uint32_t sprites = vtx(-0.3f, -0.3f, BEHIND);        /* first corner dropped */
    vtx(0.3f, 0.3f, FRONT);
    vtx(-0.3f, -0.3f, FRONT); vtx(0.3f, 0.3f, BEHIND);   /* second corner dropped */
    vtx(-0.3f, -0.3f, FRONT); vtx(0.3f, 0.3f, FRONT);
    uint32_t lines = vtx(-0.4f, 0.0f, FRONT);
    vtx(0.4f, 0.0f, FRONT); vtx(0.0f, -0.4f, FRONT); vtx(0.0f, 0.4f, FRONT);
    vtx(0.1f, 0.1f, FRONT);
    uint32_t line_strip = vtx(-0.4f, 0.0f, FRONT);
    vtx(0.0f, 0.4f, FRONT); vtx(0.0f, 0.0f, BEHIND); vtx(0.4f, 0.0f, FRONT);
    uint32_t patch = s_vtx;                              /* 4x4 control grid */
    for (int v = 0; v < 4; v++)
        for (int u = 0; u < 4; u++)
            vtx(-0.3f + 0.2f * (float)u, -0.3f + 0.2f * (float)v, FRONT);

    /* Through-mode geometry: screen pixels. */
    uint32_t t_points = vtx(10.0f, 10.0f, 0.0f);
    vtx(20.0f, 10.0f, 0.0f); vtx(30.0f, 10.0f, 0.0f);
    uint32_t t_lines = vtx(10.0f, 20.0f, 0.0f);
    vtx(40.0f, 20.0f, 0.0f); vtx(10.0f, 25.0f, 0.0f); vtx(40.0f, 25.0f, 0.0f);
    vtx(10.0f, 30.0f, 0.0f);
    uint32_t t_line_strip = vtx(50.0f, 20.0f, 0.0f);
    vtx(60.0f, 30.0f, 0.0f); vtx(70.0f, 20.0f, 0.0f); vtx(80.0f, 30.0f, 0.0f);
    uint32_t t_tris = vtx(10.0f, 40.0f, 0.0f);
    vtx(30.0f, 40.0f, 0.0f); vtx(20.0f, 60.0f, 0.0f);
    vtx(40.0f, 40.0f, 0.0f); vtx(60.0f, 40.0f, 0.0f); vtx(50.0f, 60.0f, 0.0f);
    vtx(70.0f, 40.0f, 0.0f);
    uint32_t t_strip = vtx(10.0f, 70.0f, 0.0f);
    vtx(10.0f, 90.0f, 0.0f); vtx(30.0f, 70.0f, 0.0f); vtx(30.0f, 90.0f, 0.0f);
    vtx(50.0f, 70.0f, 0.0f); vtx(50.0f, 90.0f, 0.0f);
    uint32_t t_fan = vtx(80.0f, 80.0f, 0.0f);
    vtx(70.0f, 70.0f, 0.0f); vtx(90.0f, 70.0f, 0.0f); vtx(90.0f, 90.0f, 0.0f);
    vtx(70.0f, 90.0f, 0.0f);
    uint32_t t_sprites = vtx(100.0f, 10.0f, 0.0f);
    vtx(120.0f, 30.0f, 0.0f); vtx(130.0f, 10.0f, 0.0f); vtx(150.0f, 30.0f, 0.0f);
    vtx(160.0f, 10.0f, 0.0f);

    /* Index buffers: an 8-bit transform strip into the triangle vertices and a 16-bit
     * through strip into the through strip vertices. */
    static const uint8_t idx8[5] = { 0, 1, 2, 12, 0 };
    static const uint16_t idx16[4] = { 0, 1, 2, 3 };
    memcpy(SR_HOST(INDICES), idx8, sizeof idx8);
    memcpy(SR_HOST(INDICES + 16u), idx16, sizeof idx16);

    for (uint32_t i = 0; i < 16u; i++) {               /* CLUT source words */
        uint32_t word = 0xFF000000u | i;
        memcpy(SR_HOST(CLUT_SRC + i * 4u), &word, 4);
    }

    s_pc = LIST_SUB;                                     /* CALL target */
    W(0x12, VT_THROUGH);
    prim(3, 3, t_tris);
    W(0x0B, 0);                                          /* RET */

    s_pc = LIST_MAIN;
    emit_setup();
    W(0x12, VT_TRANSFORM);
    prim(3, 13, tris);
    prim(4, 6, strip);
    prim(5, 5, fan);
    prim(0, 4, points);
    prim(6, 6, sprites);
    prim(1, 5, lines);
    prim(2, 4, line_strip);
    W(0x17, 1);                                          /* LIGHTINGENABLE for one draw */
    W(0x12, VT_TRANSFORM | VT_INDEX8);
    W(0x02, INDICES);                                    /* IADDR */
    prim(4, 5, tris);
    W(0x17, 0);
    W(0x12, VT_TRANSFORM);
    prim(7, 3, tris);                                    /* goes on with the indexed strip */
    prim(3, 0, tris);
    prim(4, 2, strip + 2u * VSTRIDE);                    /* strip too short for a triangle */
    W(0x01, patch);
    W(0x36, (2u << 8) | 2u);                             /* PATCHDIVISION 2x2 */
    W(0x37, 0);                                          /* PATCHPRIMITIVE triangles */
    W(0x05, 0x0404);                                     /* BEZIER 4x4 */
    W(0x01, patch);
    W(0x36, (1u << 8) | 1u);
    W(0x37, 2);                                          /* PATCHPRIMITIVE points */
    W(0x06, 0x0404);                                     /* SPLINE 4x4 */
    W(0x12, VT_THROUGH);
    prim(7, 1, t_points);                                /* after a vertex behind the eye: no primitives */
    W(0x12, VT_TRANSFORM);
    prim(2, 1, strip);
    W(0x12, VT_THROUGH);
    prim(7, 1, t_points);                                /* goes on with the transform-mode line strip */
    prim(0, 3, t_points);
    prim(1, 5, t_lines);
    prim(2, 4, t_line_strip);
    prim(3, 7, t_tris);
    prim(4, 6, t_strip);
    prim(5, 5, t_fan);
    prim(6, 5, t_sprites);
    prim(7, 2, t_points);                                /* goes on with the odd sprite corner */
    W(0x12, VT_THROUGH | VT_INDEX16);
    W(0x02, INDICES + 16u);
    prim(4, 4, t_strip);
    W(0xB0, CLUT_SRC & 0xFFFFFFu);                       /* CLUTADDR */
    W(0xB1, (CLUT_SRC >> 8) & 0xFF0000u);                /* CLUTADDRUPPER */
    W(0xC4, 2);                                          /* LOADCLUT: 2 blocks of 32 bytes */
    W(0xB2, 0x100000); W(0xB3, (0x04u << 16) | 64u);     /* TRANSFERSRC 0x04100000/64 */
    W(0xB4, 0x140000); W(0xB5, (0x04u << 16) | 64u);     /* TRANSFERDST 0x04140000/64 */
    W(0xEB, 0); W(0xEC, 0);                              /* TRANSFERSRCPOS/DSTPOS */
    W(0xEE, (7u << 10) | 7u);                            /* TRANSFERSIZE 8x8 */
    W(0xEA, 0);                                          /* TRANSFERSTART 16-bit */
    W(0x0A, LIST_SUB & 0xFFFFFFu);                       /* CALL */
    W(0x0F, 0);                                          /* FINISH */
    W(0x0C, 0);                                          /* END */

    s_pc = LIST_EMPTY;
    W(0x0C, 0);

    /* A CLUT load whose source span leaves the guest arena: production ends the clut_load
     * phase without counting a load (and reports the span on stderr). */
    s_pc = LIST_BAD_CLUT;
    W(0x10, 0x080000);
    W(0xB0, 0xFFFFE0);
    W(0xB1, 0x0B0000);                                   /* 0x0BFFFFE0 */
    W(0xC4, 0x3F);
    W(0x0C, 0);
}

static uint32_t depth_test_vertex(uint32_t address, uint16_t x, uint16_t y,
                                  uint16_t z, uint32_t color) {
    MEM_W32(address, color);
    MEM_W16(address + 4u, x);
    MEM_W16(address + 6u, y);
    MEM_W16(address + 8u, z);
    return address + 12u;                 /* 4-byte color alignment pads the vertex stride */
}

static void build_vram_depth_list_at(uint32_t zbp) {
    static const uint32_t through16 = (7u << 2) | (2u << 7) | (1u << 23);
    uint32_t vertex = VRAM_TEST_VERTS;
    uint32_t clear_sprite = vertex;
    vertex = depth_test_vertex(vertex, 0u, 0u, 0u, 0xFF646464u);
    vertex = depth_test_vertex(vertex, 480u, 272u, 0u, 0xFF646464u);
    uint32_t sprite_a = vertex;
    vertex = depth_test_vertex(vertex, 0u, 0u, 0x1111u, 0xFF101010u);
    vertex = depth_test_vertex(vertex, 32u, 16u, 0x1111u, 0xFF101010u);
    uint32_t sprite_b = vertex;
    vertex = depth_test_vertex(vertex, 64u, 8u, 0x2222u, 0xFF202020u);
    vertex = depth_test_vertex(vertex, 96u, 12u, 0x2222u, 0xFF202020u);
    uint32_t sprite_c = vertex;
    vertex = depth_test_vertex(vertex, 200u, 100u, 0x3333u, 0xFF303030u);
    (void)depth_test_vertex(vertex, 208u, 101u, 0x3333u, 0xFF303030u);

    s_pc = LIST_VRAM_DEPTH;
    W(0x10, 0x080000);
    W(0x9C, 0x00100000u);                /* colour base: 0x04100000 */
    W(0x9D, 512u);
    W(0xD2, 3u);                         /* 8888 */
    W(0x9E, zbp);                        /* depth base */
    W(0x9F, 512u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0x23, 1u);                         /* depth test enabled */
    W(0xDE, 1u);                         /* always pass */
    W(0x12, through16);
    W(0xD3, 1u | 0x100u | 0x200u | 0x400u); /* clear colour, alpha, depth */
    prim(6u, 2u, clear_sprite);
    W(0xD3, 0u);
    prim(6u, 2u, sprite_a);
    prim(6u, 2u, sprite_b);
    prim(6u, 2u, sprite_c);
    W(0x0C, 0u);
}

static void build_vram_cpu_write_list(void) {
    static const uint32_t through16 = (7u << 2) | (2u << 7) | (1u << 23);
    uint32_t vertex = VRAM_TEST_VERTS + 0x100u;
    uint32_t depth_sprite = vertex;
    vertex = depth_test_vertex(vertex, 0u, 0u, 0x4444u, 0xFF010203u);
    vertex = depth_test_vertex(vertex, 1u, 1u, 0x4444u, 0xFF010203u);
    uint32_t color_sprite = vertex;
    (void)depth_test_vertex(vertex, 2u, 2u, 0u, 0xFF010203u);
    (void)depth_test_vertex(vertex + 12u, 3u, 3u, 0u, 0xFF010203u);

    s_pc = LIST_VRAM_CPU_WRITE;
    W(0x10, 0x080000u);
    W(0x9C, 0x00100000u);
    W(0x9D, 512u);
    W(0xD2, 3u);
    W(0x9E, 0x0CC000u);
    W(0x9F, 512u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0x12, through16);
    W(0x23, 1u);
    W(0xDE, 4u);                         /* less */
    prim(6u, 2u, depth_sprite);
    W(0x23, 0u);
    W(0x28, 1u);                         /* logic op enabled */
    W(0xE6, 6u);                         /* XOR */
    prim(6u, 2u, color_sprite);
    W(0x0C, 0u);
}

static void build_vram_ambiguous_depth_list(uint32_t zbp, uint32_t vertex) {
    static const uint32_t through16 = (7u << 2) | (2u << 7) | (1u << 23);
    (void)depth_test_vertex(vertex, 20u, 20u, 0x1111u, 0xFF010203u);
    (void)depth_test_vertex(vertex + 12u, 21u, 21u, 0x1111u, 0xFF010203u);
    s_pc = LIST_VRAM_AMBIGUOUS;
    W(0x10, 0x080000u);
    W(0x9C, 0x00100000u);
    W(0x9D, 512u);
    W(0xD2, 3u);
    W(0x9E, zbp);
    W(0x9F, 512u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0x23, 1u);
    W(0xDE, 1u);
    W(0x21, 0u);
    W(0x28, 0u);
    W(0xD3, 0u);
    W(0x12, through16);
    prim(6u, 2u, vertex);
    W(0x0C, 0u);
}

/* The absolute address includes zbp bit 13. The 8888 view reads it linearly (PSP-GE-DEPTHMAP-001). */
static void test_ge_vram_depth_bit13_absolute_xor(void) {
    const uint32_t zbp = 0x0CE000u;
    build_vram_depth_list_at(zbp);
    expect(ge_run_list(LIST_VRAM_DEPTH, 0) == 0, "vram_depth_bit13",
           "bit-13 depth list did not reach END");
    static const struct {
        unsigned x, y;
        uint16_t z;
    } points[] = {
        { 0u, 0u, 0x1111u },
        { 64u, 8u, 0x2222u },
        { 200u, 100u, 0x3333u },
    };
    for (size_t i = 0; i < sizeof points / sizeof points[0]; i++) {
        uint32_t linear = (points[i].y * 512u + points[i].x) * 2u;
        uint32_t alias_linear = 0x04600000u + zbp + linear;
        uint32_t stored = sr_vram_cpu_address(alias_linear);
        char detail[128];
        snprintf(detail, sizeof detail, "absolute-XOR depth at x=%u y=%u", points[i].x, points[i].y);
        expect(MEM_R16(stored) == points[i].z, "vram_depth_bit13", detail);
        snprintf(detail, sizeof detail, "linear mirror depth at x=%u y=%u", points[i].x, points[i].y);
        expect(MEM_R16(alias_linear) == points[i].z, "vram_depth_bit13", detail);
    }
}

/* ---- Texture mip levels (#1373) ----
 * A through-mode sprite or triangle strip samples an 8x8 8888 texture whose levels 0-3 are one colour each,
 * so the colour drawn names the level the sampler chose. Level 1 stores its 4 texels per
 * row in a buffer 8 wide with magenta beyond them, which only a sampler ignoring that
 * level's own buffer width reaches. Levels 2 and 3 use buffer width 4: a linear texture's
 * rows are whole 16-byte lines on the PSP (ge_tex_row_bytes, PSP-GE-RASTER-001). The level
 * rules are the PSP's (PSP-GE-MIP-001, ge.c tex_detail16; hle_thread_selftest.c
 * test_ge_mip_cells_match_psp checks them against the PSP); these cases pin the PSPSDK modes
 * and keep today's level-0 output wherever mip levels are off. */
#define MIP_LIST  0x08116000u
#define MIP_VERTS 0x08118000u
#define MIP_TEX   0x08320000u
#define MIP_FB    0x04150000u
#define MIP_X     16u
#define MIP_Y     16u
#define MIP_LEVEL(mode, bias16) ((uint32_t)(mode) | (((uint32_t)(bias16) & 0xFFu) << 16))

static const uint32_t k_mip_color[4] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFFFFFFFFu };

static uint32_t mip_level_addr(unsigned level) { return MIP_TEX + level * 0x1000u; }
static unsigned mip_level_bufw(unsigned level) { return level <= 1u ? 8u : 4u; }

static void mip_fill_texture(void) {
    for (unsigned level = 0; level < 4u; level++) {
        unsigned size = 8u >> level, bufw = mip_level_bufw(level);
        for (unsigned v = 0; v < size; v++)
            for (unsigned u = 0; u < bufw; u++)
                MEM_W32(mip_level_addr(level) + (v * bufw + u) * 4u,
                        u < size ? k_mip_color[level] : 0xFFFF00FFu);
    }
}

/* Each route into the sampler must reach the mip-use count (#1373). */
enum { MIP_ROUTE_PRIM, MIP_ROUTE_STRIP, MIP_ROUTE_LARGE, MIP_ROUTE_PATCH, MIP_ROUTE_IMMEDIATE };

/* Return the RGB colour of the size x size window, or 0 if it is not uniform. */
static uint32_t mip_draw_route(int route, uint32_t max_level, uint32_t level_word,
                               uint32_t filter, unsigned size) {
    const float verts[10] = { 0.0f, 0.0f, (float)MIP_X, (float)MIP_Y, 0.0f,
                              8.0f, 8.0f, (float)(MIP_X + size), (float)(MIP_Y + size), 0.0f };
    memcpy(SR_HOST(MIP_VERTS), verts, sizeof verts);
    for (unsigned y = 0; y < 16u; y++)
        for (unsigned x = 0; x < 16u; x++)
            MEM_W32(MIP_FB + ((MIP_Y + y) * 512u + MIP_X + x) * 4u, 0u);
    s_pc = MIP_LIST;
    W(0x10, 0x080000u);                     /* BASE */
    W(0x9C, MIP_FB & 0x00FFFFFFu);          /* FRAMEBUFPTR */
    W(0x9D, 512u);
    W(0xD2, 3u);                            /* 8888 */
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0xD3, 0u);                            /* not clear mode */
    W(0x21, 0u); W(0x22, 0u); W(0x23, 0u); W(0x24, 0u); W(0x27, 0u); W(0x28, 0u);
    for (unsigned level = 0; level < 4u; level++) {
        uint32_t addr = mip_level_addr(level), size_log2 = 3u - level;
        W(0xA0 + level, addr & 0x00FFFFFFu);                         /* TEXADDRn */
        W(0xA8 + level, ((addr >> 8) & 0x00FF0000u) | mip_level_bufw(level));
        W(0xB8 + level, (size_log2 << 8) | size_log2);              /* TEXSIZEn */
    }
    W(0xC2, max_level << 16);               /* TEXMODE: highest level, unswizzled */
    W(0xC3, 3u);                            /* TEXFORMAT 8888 */
    W(0xC6, filter);                        /* TEXFILTER */
    W(0xC7, 0u);                            /* TEXWRAP repeat */
    W(0xC8, level_word);                    /* TEXLEVEL */
    W(0xC9, 3u | 0x100u);                   /* TEXFUNC replace, RGBA */
    W(0x1E, 1u);                            /* TEXTUREMAPENABLE */
    if (route == MIP_ROUTE_PATCH) {
        /* A 4x4 BEZIER patch of zeroed transform-mode control points: it draws nothing visible,
         * but it takes the patch route into the sampler state, which is all the count reads. */
        static const unsigned char zeros[16 * 20];
        memcpy(SR_HOST(MIP_VERTS), zeros, sizeof zeros);
        W(0x12, 3u | (3u << 7));            /* float UV and position, transform mode */
        W(0x36, (1u << 8) | 1u);            /* PATCHDIVISION 1x1 */
        W(0x37, 0u);                        /* PATCHPRIMITIVE triangles */
        W(0x01, MIP_VERTS);
        W(0x05, 0x0404u);                   /* BEZIER 4x4 */
    } else if (route == MIP_ROUTE_IMMEDIATE) {
        /* An immediate sprite: texture flag in VAP, VTCS/VTCT normalized (1.0 is the level-0 size). */
        const uint32_t flags = 0x00200000u;                  /* GE_IMM_TEXTURE */
        W(0x12, 3u | (3u << 7) | (1u << 23));
        W(0xF6, 0x00FFFFFFu);                                /* VCV: white */
        W(0xF8, 255u);                                       /* VFC */
        W(0xF3, 0u); W(0xF4, 0u);                            /* VTCS, VTCT */
        W(0xF0, 0x8000u + MIP_X * 16u); W(0xF1, 0x8000u + MIP_Y * 16u); W(0xF2, 0u);
        W(0xF7, (6u << 8) | 0xFFu | flags);                  /* sprite, first corner */
        W(0xF3, 0x3F8000u); W(0xF4, 0x3F8000u);              /* 1.0 */
        W(0xF0, 0x8000u + (MIP_X + size) * 16u); W(0xF1, 0x8000u + (MIP_Y + size) * 16u);
        W(0xF7, (7u << 8) | 0xFFu | flags);                  /* second corner flushes the sprite */
    } else {
        W(0x12, 3u | (3u << 7) | (1u << 23));   /* float UV and position, through mode */
        if (route == MIP_ROUTE_STRIP || route == MIP_ROUTE_LARGE) {
            const float side = route == MIP_ROUTE_LARGE ? 6144.0f : (float)size;
            const float x = MIP_X, y = MIP_Y;
            const float strip[20] = { 0, 0, x, y, 0,         8, 0, x + side, y, 0,
                                      0, 8, x, y + side, 0,  8, 8, x + side, y + side, 0 };
            memcpy(SR_HOST(MIP_VERTS), strip, sizeof strip);
            prim(4u, 4u, MIP_VERTS);
        } else {
            prim(6u, 2u, MIP_VERTS);
        }
    }
    W(0x0C, 0u);
    expect(ge_run_list(MIP_LIST, 0) == 0, "mip_draw", "list did not reach END");
    uint32_t first = MEM_R32(MIP_FB + (MIP_Y * 512u + MIP_X) * 4u) & 0x00FFFFFFu;
    for (unsigned y = 0; y < size; y++)
        for (unsigned x = 0; x < size; x++)
            if ((MEM_R32(MIP_FB + ((MIP_Y + y) * 512u + MIP_X + x) * 4u) & 0x00FFFFFFu) != first)
                return 0u;
    return first;
}

/* ---- Sprites clamped to the scissor (#3407, path 5) ----
 * A through-mode sprite shades only the pixels the scissor and the target let it write: the
 * pixels drawn are the same as with the full-screen scissor, nothing is written outside the
 * scissor, and the sprite's other pixels are never shaded (ge_sprite_selftest_shaded_pixels). */
#define SCIS_LIST  0x08170000u
#define SCIS_VERTS 0x08174000u
#define SCIS_TEX   0x08178000u
#define SCIS_FB    0x04150000u
#define SCIS_SIZE  64u

uint64_t ge_sprite_selftest_shaded_pixels(void);

/* Draw a SCIS_SIZE-square textured sprite at (x, y) under the scissor (x1,y1)-(x2,y2), after
 * zeroing the 128x128 framebuffer corner; returns the pixels it shaded, or UINT64_MAX when the
 * list did not end. */
static uint64_t scissor_sprite_draw(float x, float y, unsigned x1, unsigned y1, unsigned x2,
                                    unsigned y2) {
    const float verts[10] = { 0.0f, 0.0f, x, y, 0.0f,
                              16.0f, 16.0f, x + (float)SCIS_SIZE, y + (float)SCIS_SIZE, 0.0f };
    memcpy(SR_HOST(SCIS_VERTS), verts, sizeof verts);
    for (unsigned row = 0; row < 128u; row++)
        for (unsigned col = 0; col < 128u; col++)
            MEM_W32(SCIS_FB + (row * 512u + col) * 4u, 0u);
    s_pc = SCIS_LIST;
    W(0x10, 0x080000u);                     /* BASE */
    W(0x9C, SCIS_FB & 0x00FFFFFFu);         /* FRAMEBUFPTR */
    W(0x9D, 512u);
    W(0xD2, 3u);                            /* 8888 */
    W(0xD4, (y1 << 10) | x1);               /* SCISSOR1 */
    W(0xD5, (y2 << 10) | x2);               /* SCISSOR2 */
    W(0xD3, 0u);                            /* not clear mode */
    W(0x21, 0u); W(0x22, 0u); W(0x23, 0u); W(0x24, 0u); W(0x27, 0u); W(0x28, 0u);
    W(0xA0, SCIS_TEX & 0x00FFFFFFu);        /* TEXADDR0 */
    W(0xA8, ((SCIS_TEX >> 8) & 0x00FF0000u) | 16u);
    W(0xB8, (4u << 8) | 4u);                /* TEXSIZE0 16x16 */
    W(0xC2, 0u);                            /* TEXMODE: one level, unswizzled */
    W(0xC3, 3u);                            /* TEXFORMAT 8888 */
    W(0xC6, 1u | (1u << 8));                /* TEXFILTER linear, both ways */
    W(0xC7, 0u);                            /* TEXWRAP repeat */
    W(0xC8, 0u);
    W(0xC9, 3u | 0x100u);                   /* TEXFUNC replace, RGBA */
    W(0x1E, 1u);                            /* TEXTUREMAPENABLE */
    W(0x12, 3u | (3u << 7) | (1u << 23));   /* float UV and position, through mode */
    prim(6u, 2u, SCIS_VERTS);
    W(0x0C, 0u);
    uint64_t before = ge_sprite_selftest_shaded_pixels();
    if (ge_run_list(SCIS_LIST, 0) != 0) return UINT64_MAX;
    return ge_sprite_selftest_shaded_pixels() - before;
}

static void test_ge_sprite_scissor_clamp(void) {
    for (unsigned v = 0; v < 16u; v++)
        for (unsigned u = 0; u < 16u; u++)
            MEM_W32(SCIS_TEX + (v * 16u + u) * 4u,
                    0xFF000000u | (u * 0x11u) | ((v * 0x11u) << 8) | (((u ^ v) * 0x0Fu) << 16));
    static uint32_t full[128u * 128u];
    uint64_t shaded = scissor_sprite_draw(20.0f, 24.0f, 0u, 0u, 479u, 271u);
    char detail[160];
    snprintf(detail, sizeof detail, "full scissor shaded %" PRIu64 " pixels, expected %u",
             shaded, SCIS_SIZE * SCIS_SIZE);
    expect(shaded == (uint64_t)SCIS_SIZE * SCIS_SIZE, "sprite_scissor_clamp", detail);
    for (unsigned row = 0; row < 128u; row++)
        for (unsigned col = 0; col < 128u; col++)
            full[row * 128u + col] = MEM_R32(SCIS_FB + (row * 512u + col) * 4u);

    static const struct { unsigned x1, y1, x2, y2; uint64_t want; const char *name; } cases[] = {
        { 30u, 40u, 45u, 50u, 16u * 11u, "inside the sprite" },
        { 0u, 0u, 23u, 27u, 4u * 4u, "over the sprite's top-left corner" },
        { 70u, 80u, 127u, 127u, 14u * 8u, "over the sprite's bottom-right corner" },
        { 100u, 100u, 120u, 120u, 0u, "beside the sprite" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        shaded = scissor_sprite_draw(20.0f, 24.0f, cases[i].x1, cases[i].y1, cases[i].x2,
                                     cases[i].y2);
        snprintf(detail, sizeof detail, "scissor %s shaded %" PRIu64 " pixels, expected %" PRIu64,
                 cases[i].name, shaded, cases[i].want);
        expect(shaded == cases[i].want, "sprite_scissor_clamp", detail);
        unsigned wrong = 0u;
        for (unsigned row = 0; row < 128u; row++) {
            for (unsigned col = 0; col < 128u; col++) {
                int inside = col >= cases[i].x1 && col <= cases[i].x2 &&
                             row >= cases[i].y1 && row <= cases[i].y2;
                uint32_t want = inside ? full[row * 128u + col] : 0u;
                if (MEM_R32(SCIS_FB + (row * 512u + col) * 4u) != want) wrong++;
            }
        }
        snprintf(detail, sizeof detail, "scissor %s: %u pixels differ from the full-scissor draw "
                 "inside it, or are written outside it", cases[i].name, wrong);
        expect(wrong == 0u, "sprite_scissor_clamp", detail);
    }
}

/* A transform-mode sprite with w 1 at 100.5 to 112.5 covers 12 pixels. With 12 texels it keeps the pixels' edges, so
 * the first pixel reads the first texel, also when float maths made the 12 a hair too large (13/256 and 25/256 times
 * 256). With more texels than pixels it keeps the distance from its corner to the first pixel's centre (#2808). */
static void test_ge_sprite_one_to_one(void) {
    static const struct { float a, b, ca, cb; int low, step; const char *name; } cases[] = {
        { 100.5f, 112.5f, 13.0f, 25.0f, 13, 1, "12 texels" },
        { 100.5f, 112.5f, 12.999999f, 25.0f, 13, 1, "a hair over 12 texels" },
        { 112.5f, 100.5f, 25.0f, 12.999999f, 13, 1, "the corners the other way round" },
        { 100.5f, 112.5f, 25.0f, 12.999999f, 24, -1, "mirrored" },
    };
    char detail[160];
    for (int columns = 0; columns < 2; columns++) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            int first = 0, end = 0, wrong = 0;
            float from = 0.0f, to = 0.0f;
            ge_sprite_span(cases[i].a, 1.0f, cases[i].b, 1.0f, 1, columns, cases[i].ca, cases[i].cb, &first, &end, &from, &to);
            for (int k = 0; k < 12; k++) {
                const float at = from + (to - from) * ((float)k + 0.5f) / 12.0f;
                wrong += (int)floorf(at) != cases[i].low + k * cases[i].step;
            }
            snprintf(detail, sizeof detail, "%s: pixels %d to %d, coordinate %.7f to %.7f, %d wrong texels",
                     cases[i].name, first, end, (double)from, (double)to, wrong);
            expect(first == 100 && end == 112 && !wrong, "sprite_one_to_one", detail);
        }
        /* An eighth of a texel more than 12 is a shrinking texture: half a pixel's step before the corner's texel. */
        int first = 0, end = 0;
        float from = 0.0f, to = 0.0f;
        ge_sprite_span(100.5f, 1.0f, 112.5f, 1.0f, 1, columns, 12.875f, 25.0f, &first, &end, &from, &to);
        snprintf(detail, sizeof detail, "12.125 texels: coordinate %.7f to %.7f", (double)from, (double)to);
        expect(fabsf(from - (12.875f - 12.125f / 24.0f)) < 1e-4f && fabsf(to - (25.0f - 12.125f / 24.0f)) < 1e-4f,
               "sprite_one_to_one", detail);
    }
}

/* The mip-use count is the evidence that a title enables mipmapping (#1373), so a route that
 * textures without reaching it would let a title mip unseen. Each route counts once with a mip
 * filter and a highest level above 0, and not at all with either off; the "GE mip:" line has
 * printed exactly once by the end, however many draws were counted. */
static void test_ge_mip_use_trace_routes(void) {
    static const struct { int route; const char *name; } routes[] = {
        { MIP_ROUTE_PRIM, "prim" }, { MIP_ROUTE_PATCH, "patch" },
        { MIP_ROUTE_IMMEDIATE, "immediate" },
    };
    static const struct { uint32_t max_level, min_filter; unsigned long want; } states[] = {
        { 3u, 4u, 1ul },   /* mip filter and a highest level: counted */
        { 0u, 4u, 0ul },   /* highest level 0 */
        { 3u, 1u, 0ul },   /* no mip filter bit */
    };
    mip_fill_texture();
    for (size_t r = 0; r < sizeof routes / sizeof routes[0]; r++) {
        for (size_t k = 0; k < sizeof states / sizeof states[0]; k++) {
            unsigned long before = g_ge_mip_draws;
            (void)mip_draw_route(routes[r].route, states[k].max_level, MIP_LEVEL(1, 16),
                                 states[k].min_filter, 8u);
            char detail[128];
            snprintf(detail, sizeof detail, "%s route, max level %u, filter %u: count rose by %lu, expected %lu",
                     routes[r].name, (unsigned)states[k].max_level, (unsigned)states[k].min_filter,
                     g_ge_mip_draws - before, states[k].want);
            expect(g_ge_mip_draws - before == states[k].want, "mip_use_trace_routes", detail);
        }
    }
    expect(g_ge_mip_lines_printed == 1ul, "mip_use_trace_once",
           "the GE mip: line was not printed exactly once");
}

/* ---- Projected texture coordinates (#5673) ----
 *
 * Texture map mode 1 gives s, t and q from a matrix. Each case draws a quad of two triangles whose
 * q changes along x, over a 256 x 8 texture whose texel holds its own u and v, and checks every
 * pixel against s / q and t / q worked out at that pixel's centre; where q is zero or below, the
 * PSP takes the last texel (the public pspautotests recording gpu/texmtx/negq). The same formula
 * is checked across a line and at points. Every vertex lands on the 1/16 pixel grid. */
#define PRJ_LIST  0x08116000u
#define PRJ_VERTS 0x08118000u
#define PRJ_TEX   0x08320000u
#define PRJ_FB    0x04150000u
#define PRJ_TW    256u
#define PRJ_TH    8u
#define PRJ_ROWS  16u
#define PRJ_NONE  0xFF00FF00u   /* the target before the draw: no texel has a green of 255 */

typedef struct {
    const char *name;
    float s1, s0, q1, q0;     /* s = s1 * x + s0, q = q1 * x + q0, t = 1/2 + y/2 */
    float w1;                 /* clip w = 1 + w1 * (x + 1) */
    float near_x;             /* pixels whose x lies below this are cut by the near plane */
    uint32_t type;            /* 4 a strip of two triangles, 1 a line, 0 points */
    uint32_t wrap;            /* TEXWRAP: 0x101 clamps both axes */
} ProjCase;

static void proj_draw(const ProjCase *c) {
    static const float identity43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    const float tgen[12] = { c->s1, 0, c->q1,  0, 0.5f, 0,  0, 0, 0,  c->s0, 0.5f, c->q0 };
    /* w = 1 + w1 + w1 x; z puts the near plane (z + w = 0) at near_x. */
    const float cz = c->near_x > -1.0f ? -(1.0f + c->w1 + c->w1 * c->near_x) : 0.0f;
    const float proj[16] = { 1, 0, 0, c->w1,  0, 1, 0, 0,  0, 0, 0, 0,  0, 0, cz, 1.0f + c->w1 };
    const unsigned count = c->type == 0u ? 9u : c->type == 1u ? 2u : 4u;
    for (unsigned i = 0; i < count; i++) {
        float v[3] = { (i & 1u) ? 1.0f : -1.0f, (i & 2u) ? 1.0f : -1.0f, 0.0f };
        if (c->type == 0u) v[0] = -0.875f + 0.21f * (float)i;
        if (c->type != 4u) v[1] = 0.0625f;
        memcpy(SR_HOST(PRJ_VERTS + i * 12u), v, sizeof v);
    }
    for (uint32_t i = 0; i < 256u * PRJ_ROWS; i++) MEM_W32(PRJ_FB + i * 4u, PRJ_NONE);
    s_pc = PRJ_LIST;
    W(0x10, 0x080000); W(0x13, 0);
    W(0x9C, PRJ_FB & 0xFFFFFFu); W(0x9D, ((PRJ_FB >> 8) & 0xFF0000u) | 256u);
    W(0xD2, 3); W(0xD3, 0);
    W(0xD4, 0); W(0xD5, ((PRJ_ROWS - 1u) << 10) | 255u);
    W(0xD6, 0); W(0xD7, 0xFFFF);
    W(0x1C, 1); W(0x1D, 0); W(0x17, 0); W(0x1F, 0);
    for (uint32_t r = 0x20; r <= 0x28; r++) W(r, 0);
    W(0xE7, 1); W(0xE8, 0); W(0xE9, 0); W(0x50, 1);
    W(0x42, f24(128.0f)); W(0x43, f24(8.0f)); W(0x44, f24(100.0f));   /* x -1..1 over columns 0..255 */
    W(0x45, f24(128.0f)); W(0x46, f24(8.0f)); W(0x47, f24(30000.0f));
    W(0x4C, 0); W(0x4D, 0);
    matrix(0x3A, 0x3B, identity43, 12);
    matrix(0x3C, 0x3D, identity43, 12);
    matrix(0x3E, 0x3F, proj, 16);
    matrix(0x40, 0x41, tgen, 12);
    W(0xA0, PRJ_TEX & 0xFFFFFFu); W(0xA8, ((PRJ_TEX >> 8) & 0xFF0000u) | PRJ_TW);
    W(0xB8, (3u << 8) | 8u);
    W(0xC0, 1); W(0xC2, 0); W(0xC3, 3); W(0xC6, 0); W(0xC7, c->wrap); W(0xC8, 0);
    W(0xC9, 3u | 0x100u); W(0xCB, 0);
    W(0x54, 0xFFFFFF); W(0x55, 0xFFFFFF); W(0x58, 0xFF);
    W(0x1E, 1);
    W(0x12, 3u << 7);                                /* float position, transform mode */
    prim(c->type, count, PRJ_VERTS);
    W(0x0C, 0);
    expect(ge_run_list(PRJ_LIST, 0) == 0, c->name, "list did not reach END");
}

static double proj_texel(double num, double q, uint32_t size, uint32_t clamped) {
    double f = num / q * (double)size;
    if (!clamped) f -= floor(f / (double)size) * (double)size;
    return f < 0.0 ? 0.0 : f > (double)size - 0.5 ? (double)size - 0.5 : f;
}

/* Whether `got` is the texel that holds coordinate `f`, or the next one within rounding of it. */
static int proj_texel_is(uint32_t got, double f) {
    return got == (uint32_t)floor(f - 0.005 < 0.0 ? 0.0 : f - 0.005) || got == (uint32_t)floor(f + 0.005);
}

static void test_ge_projected_texture(void) {
    static const ProjCase cases[] = {
        { "projected_texture[in-front]", 0.5f, 0.5f, 1.0f, 1.5f, 0.0f, -2.0f, 4u, 0x101u },
        { "projected_texture[repeat]", 3.0f, 0.5f, 1.0f, 1.5f, 0.0f, -2.0f, 4u, 0u },
        { "projected_texture[crossing]", 0.125f, 0.125f, 1.0f, 0.25f, 0.0f, -2.0f, 4u, 0x101u },
        { "projected_texture[crossing, repeat]", 0.125f, 0.125f, -1.0f, 0.25f, 0.0f, -2.0f, 4u, 0u },
        { "projected_texture[behind]", 0.5f, 0.5f, 1.0f, -2.0f, 0.0f, -2.0f, 4u, 0x101u },
        { "projected_texture[perspective]", 0.5f, 0.5f, 1.0f, 1.5f, 0.5f, -2.0f, 4u, 0x101u },
        { "projected_texture[perspective, crossing]", 0.125f, 0.125f, 1.0f, 0.25f, 0.5f, -2.0f, 4u, 0x101u },
        { "projected_texture[near plane]", 0.5f, 0.5f, 1.0f, 1.5f, 0.5f, -1.0f / 3.0f, 4u, 0x101u },
        { "projected_texture[parallel]", 0.5f, 0.5f, 0.0f, 2.0f, 0.5f, -2.0f, 4u, 0x101u },
        { "projected_texture[line]", 0.5f, 0.5f, 1.0f, 1.5f, 0.0f, -2.0f, 1u, 0x101u },
        { "projected_texture[line, crossing]", 0.125f, 0.125f, 1.0f, 0.25f, 0.5f, -2.0f, 1u, 0x101u },
        { "projected_texture[points]", 0.125f, 0.125f, 1.0f, 0.25f, 0.0f, -2.0f, 0u, 0x101u },
    };
    for (uint32_t v = 0; v < PRJ_TH; v++)
        for (uint32_t u = 0; u < PRJ_TW; u++)
            MEM_W32(PRJ_TEX + (v * PRJ_TW + u) * 4u, 0xFF000000u | u | (v << 8));
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const ProjCase *c = &cases[k];
        proj_draw(c);
        unsigned drawn = 0, wrong = 0, behind = 0;
        char what[200] = "";
        for (uint32_t y = 0; y < PRJ_ROWS; y++)
            for (uint32_t px = 0; px < 256u; px++) {
                const uint32_t got = MEM_R32(PRJ_FB + (y * 256u + px) * 4u);
                /* The pixel's centre in clip space over w, and the x and y it came from; a point
                 * samples its own vertex. */
                double n = ((double)px + 0.5 - 128.0) / 128.0, m = ((double)y + 0.5 - 8.0) / 8.0;
                if (c->type != 4u) m = 0.0625;
                double x = n * (1.0 + c->w1) / (1.0 - n * c->w1);
                if (c->type == 0u) x = -0.875 + 0.21 * floor((x + 0.875) / 0.21 + 0.5);
                const double w = 1.0 + c->w1 + c->w1 * x, yy = c->type == 4u ? m * w : m;
                if (got == PRJ_NONE) {
                    if (c->type == 4u && x > (c->near_x > -1.0f ? c->near_x : -1.0f) + 0.02 && x < 0.98 &&
                        fabs(yy) < 0.98 && !wrong++)
                        snprintf(what, sizeof what, "pixel (%u,%u) was not drawn", (unsigned)px, (unsigned)y);
                    continue;
                }
                drawn++;
                const double q = c->q1 * x + c->q0;
                if (fabs(q) < 0.004) continue;       /* q = 0 passes through this pixel */
                double u = 255.5, v = 7.5;           /* behind the projection: the last texel */
                if (q > 0.0) {
                    u = proj_texel(c->s1 * x + c->s0, q, PRJ_TW, c->wrap & 1u);
                    v = proj_texel(0.5 * yy + 0.5, q, PRJ_TH, (c->wrap >> 8) & 1u);
                } else {
                    behind++;
                }
                if ((!proj_texel_is(got & 0xFFu, u) || !proj_texel_is((got >> 8) & 0xFFu, v)) && !wrong++)
                    snprintf(what, sizeof what, "pixel (%u,%u) shows texel (%u,%u), s/q and t/q there give (%.2f,%.2f)",
                             (unsigned)px, (unsigned)y, (unsigned)(got & 0xFFu), (unsigned)((got >> 8) & 0xFFu), u, v);
            }
        char all[256];
        snprintf(all, sizeof all, "%u of %u pixels wrong, the first: %s", wrong, drawn, what);
        expect(wrong == 0u, c->name, all);
        expect(drawn >= (c->type == 0u ? 9u : c->type == 1u ? 120u : 900u), c->name, "too little drawn to compare");
        if (c->q0 < c->q1 || c->q1 < 0.0f) expect(behind > 0u, c->name, "no pixel behind the projection");
    }
    /* A matrix whose q row gives 0 for every vertex keeps q = 1, as before #5673 (unmeasured). */
    const ProjCase flat = { "projected_texture[no q row]", 0.5f, 0.5f, 0.0f, 0.0f, 0.0f, -2.0f, 4u, 0x101u };
    proj_draw(&flat);
    const uint32_t mid = MEM_R32(PRJ_FB + (8u * 256u + 128u) * 4u);
    expect((mid & 0xFFu) == 128u, flat.name, "a matrix that leaves q at 0 does not sample s itself");
    printf("PROJECTED_TEXTURE cases=%u\n", (unsigned)(sizeof cases / sizeof cases[0]) + 1u);
}

/* ---- Textures declared larger than 512 (#5675) ----
 *
 * The coordinates follow the size TEXSIZE declares, but the GE reads 512 texels a side: a clamped
 * axis repeats texel 511 past it (the public pspautotests recording gpu/textures/size) and a
 * repeating one takes the index modulo 512. The texture's rows and columns past 511 hold a colour
 * no pixel may show. */
#define TSZ_LIST  0x08116000u
#define TSZ_VERTS 0x08118000u
#define TSZ_TEX   0x08800000u
#define TSZ_FB    0x04150000u
#define TSZ_STRAY 0xFFFF00FFu

static void test_ge_texture_declared_size(void) {
    static const struct {
        const char *name;
        uint32_t wlog2, hlog2, wrap;
        int along_v, xform;       /* the coordinate that runs over the declared size; transform mode */
        uint32_t filter;
    } cases[] = {
        { "declared_size[1024x1 clamp]", 10u, 0u, 0x101u, 0, 0, 0u },
        { "declared_size[1024x1 clamp, linear]", 10u, 0u, 0x101u, 0, 0, 0x101u },
        { "declared_size[1024x1 repeat]", 10u, 0u, 0u, 0, 0, 0u },
        { "declared_size[1x1024 clamp]", 0u, 10u, 0x101u, 1, 0, 0u },
        { "declared_size[1x1024 repeat]", 0u, 10u, 0u, 1, 0, 0u },
        { "declared_size[32768x1 clamp]", 15u, 0u, 0x101u, 0, 0, 0u },
        { "declared_size[1024x1 clamp, transform]", 10u, 0u, 0x101u, 0, 1, 0u },
        { "declared_size[512x1 clamp]", 9u, 0u, 0x101u, 0, 0, 0u },
    };
    static const float identity43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float identity44[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const uint32_t w = 1u << cases[k].wlog2, h = 1u << cases[k].hlog2;
        const uint32_t bufw = w < 4u ? 4u : w > 1024u ? 1024u : w;
        const uint32_t rows = h > 1024u ? 1024u : h, size = cases[k].along_v ? h : w;
        for (uint32_t y = 0; y < rows; y++)
            for (uint32_t x = 0; x < bufw; x++) {
                const uint32_t i = cases[k].along_v ? y : x;
                MEM_W32(TSZ_TEX + (y * bufw + x) * 4u, i > 511u ? TSZ_STRAY : 0xFF000000u | (i & 0xFFu) | ((i >> 8) << 8));
            }
        for (uint32_t i = 0; i < 256u * 2u; i++) MEM_W32(TSZ_FB + i * 4u, 0u);
        const float s1 = cases[k].xform ? 1.0f : (float)size;
        const float x0 = cases[k].xform ? -1.0f : 0.0f, x1 = cases[k].xform ? 1.0f : 256.0f;
        const float y0 = cases[k].xform ? -1.0f : 0.0f, y1 = cases[k].xform ? 1.0f : 2.0f;
        for (unsigned i = 0; i < 4u; i++) {
            const float a = (i & 1u) ? s1 : 0.0f;
            const float v[5] = { cases[k].along_v ? 0.0f : a, cases[k].along_v ? a : 0.0f,
                                 (i & 1u) ? x1 : x0, (i & 2u) ? y1 : y0, 0.0f };
            memcpy(SR_HOST(TSZ_VERTS + i * 20u), v, sizeof v);
        }
        s_pc = TSZ_LIST;
        W(0x10, 0x080000); W(0x13, 0);
        W(0x9C, TSZ_FB & 0xFFFFFFu); W(0x9D, ((TSZ_FB >> 8) & 0xFF0000u) | 256u);
        W(0xD2, 3); W(0xD3, 0);
        W(0xD4, 0); W(0xD5, (1u << 10) | 255u);
        W(0xD6, 0); W(0xD7, 0xFFFF);
        W(0x1C, 1); W(0x1D, 0); W(0x17, 0); W(0x1F, 0);
        for (uint32_t r = 0x20; r <= 0x28; r++) W(r, 0);
        W(0xE7, 1); W(0xE8, 0); W(0xE9, 0); W(0x50, 1);
        W(0x42, f24(128.0f)); W(0x43, f24(1.0f)); W(0x44, f24(100.0f));
        W(0x45, f24(128.0f)); W(0x46, f24(1.0f)); W(0x47, f24(30000.0f));
        W(0x4C, 0); W(0x4D, 0);
        matrix(0x3A, 0x3B, identity43, 12);
        matrix(0x3C, 0x3D, identity43, 12);
        matrix(0x3E, 0x3F, identity44, 16);
        W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, 0); W(0x4B, 0);
        W(0xA0, TSZ_TEX & 0xFFFFFFu); W(0xA8, ((TSZ_TEX >> 8) & 0xFF0000u) | bufw);
        W(0xB8, (cases[k].hlog2 << 8) | cases[k].wlog2);
        W(0xC0, 0); W(0xC2, 0); W(0xC3, 3); W(0xC6, cases[k].filter); W(0xC7, cases[k].wrap); W(0xC8, 0);
        W(0xC9, 3u | 0x100u); W(0xCB, 0);
        W(0x1E, 1);
        W(0x12, 3u | (3u << 7) | (cases[k].xform ? 0u : 1u << 23));
        prim(4u, 4u, TSZ_VERTS);
        W(0x0C, 0);
        expect(ge_run_list(TSZ_LIST, 0) == 0, cases[k].name, "list did not reach END");
        unsigned wrong = 0;
        char what[160] = "";
        for (uint32_t px = 0; px < 256u; px++) {
            const uint32_t got = MEM_R32(TSZ_FB + px * 4u) & 0xFFFFFFu;   /* alpha keeps the stencil */
            /* Texel floor(u); linear: the tap floor(u - 0.5) and, at a step of 2, half the next one. */
            const double u = ((double)px + 0.5) * (double)size / 256.0;
            const int clamped = cases[k].wrap != 0u;
            int texel = (int)floor(cases[k].filter ? u - 0.5 : u), next = texel + 1;
            texel = clamped ? (texel > 511 ? 511 : texel) : texel & 511;
            next = clamped ? (next > 511 ? 511 : next) : next & 511;
            int r = texel & 0xFF, g = texel >> 8;
            if (cases[k].filter) { r = (r + (next & 0xFF)) / 2; g = (g + (next >> 8)) / 2; }
            const uint32_t want = (uint32_t)r | ((uint32_t)g << 8);
            if (got != want && !wrong++)
                snprintf(what, sizeof what, "pixel %u shows %06x, texel %d is %06x", (unsigned)px, (unsigned)got,
                         texel, (unsigned)want);
        }
        char all[200];
        snprintf(all, sizeof all, "%u of 256 pixels wrong, the first: %s", wrong, what);
        expect(wrong == 0u, cases[k].name, all);
    }
    printf("TEXTURE_DECLARED_SIZE cases=%u\n", (unsigned)(sizeof cases / sizeof cases[0]));
}

static void test_ge_texture_mip_levels(int route, const char *shape) {
    enum { RED = 0, GREEN = 1, BLUE = 2 };
    static const struct {
        const char *name;
        uint32_t max_level, level_word, min_filter;
        unsigned size;
        int level;            /* expected level, or -1 for the blend below */
    } cases[] = {
        /* Mip levels off: level 0 exactly as before. */
        { "highest_level_0",  0u, MIP_LEVEL(1, 16),  4u, 8u,  RED },
        { "non_mip_filter",   3u, MIP_LEVEL(1, 32),  1u, 8u,  RED },
        { "constant_level_0", 3u, MIP_LEVEL(1, 0),   4u, 8u,  RED },
        /* Constant: the bias names the level, clamped to the highest level. */
        { "constant_level_1", 3u, MIP_LEVEL(1, 16),  4u, 8u,  GREEN },
        { "constant_level_2", 3u, MIP_LEVEL(1, 32),  4u, 8u,  BLUE },
        { "constant_clamped", 1u, MIP_LEVEL(1, 48),  4u, 8u,  GREEN },
        /* Automatic: log2 of the texel footprint plus the bias. */
        { "auto_magnified",   3u, MIP_LEVEL(0, 0),   4u, 16u, RED },
        { "auto_one_to_one",  3u, MIP_LEVEL(0, 0),   4u, 8u,  RED },
        { "auto_minified",    3u, MIP_LEVEL(0, 0),   4u, 2u,  BLUE },
        { "auto_biased",      3u, MIP_LEVEL(0, -16), 4u, 2u,  GREEN },
        { "auto_clamped",     1u, MIP_LEVEL(0, 0),   4u, 1u,  GREEN },
        /* Slope with TEXLODSLOPE 0: its logarithm is -2032, so level 0. */
        { "slope_level_0",    3u, MIP_LEVEL(2, 16),  4u, 2u,  RED },
        /* GU_NEAREST_MIPMAP_LINEAR at lod 0.5: half of level 0 and half of level 1. */
        { "linear_between",   3u, MIP_LEVEL(1, 8),   6u, 8u,  -1 },
    };
    mip_fill_texture();
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint32_t want = (cases[i].level >= 0 ? k_mip_color[cases[i].level] : 0x007F7Fu) & 0x00FFFFFFu;
        unsigned long mip_before = g_ge_mip_draws;
        uint32_t got = mip_draw_route(route, cases[i].max_level, cases[i].level_word,
                                      cases[i].min_filter, cases[i].size);
        char detail[128];
        snprintf(detail, sizeof detail, "%s colour 0x%08" PRIx32 ", expected 0x%08" PRIx32,
                 shape, got, want);
        expect(got == want, cases[i].name, detail);
        /* The run's mip-use trace counts exactly the draws that sample levels: a mip filter and a
         * highest level above 0. It is the evidence that a title enables mipmapping (#1373). */
        unsigned long mip_expected = ((cases[i].min_filter & 4u) && cases[i].max_level > 0u) ? 1ul : 0ul;
        snprintf(detail, sizeof detail, "g_ge_mip_draws rose by %lu, expected %lu",
                 g_ge_mip_draws - mip_before, mip_expected);
        expect(g_ge_mip_draws - mip_before == mip_expected, "mip_use_trace", detail);
    }
    printf("MIP cases=%u (%s)\n", (unsigned)(sizeof cases / sizeof cases[0]), shape);
}

/* PSP-GE-MIP-001 uses solid colours. These checks preserve the software GE's filter
 * choice and wide edges, neither of which that PSP recording measures. */
static void test_ge_triangle_filters(void) {
    static const uint32_t filters[] = { 0u, 0x101u, 1u, 0x100u };
    static const unsigned sizes[] = { 4u, 16u };
    uint32_t tile[4][16 * 16];
    for (unsigned i = 0; i < 64u; i++)
        MEM_W32(MIP_TEX + i * 4u, 0xFF000001u + i * 0x030201u);
    for (unsigned s = 0; s < 2u; s++) {
        const unsigned size = sizes[s], minified = size < 8u;
        for (unsigned f = 0; f < 4u; f++) {
            mip_draw_route(MIP_ROUTE_STRIP, 0u, 0u, filters[f], size);
            for (unsigned i = 0; i < size * size; i++)
                tile[f][i] = MEM_R32(MIP_FB + ((MIP_Y + i / size) * 512u + MIP_X + i % size) * 4u);
        }
        const size_t bytes = size * size * sizeof tile[0][0];
        expect(memcmp(tile[0], tile[1], bytes) != 0, "triangle_filter", "nearest and linear look alike");
        expect(memcmp(tile[2], tile[minified], bytes) == 0, "triangle_filter", "wrong minification filter");
        expect(memcmp(tile[3], tile[!minified], bytes) == 0, "triangle_filter", "wrong magnification filter");
    }
    /* At the first corner the edge is nearly (6144 * 16)^2. The whole window
     * samples texel (0, 0) unless the weight lost its high bits. */
    expect(mip_draw_route(MIP_ROUTE_LARGE, 0u, 0u, 0u, 16u) == 1u,
           "triangle_large", "wide edge changed the texel");
}

/* Check both layouts against the CPU views (PSP-GE-DEPTHMAP-001), including
 * a partial block and an unsupported stride after success at the same base. */
static void test_ge_zbuf_span_bounds_cache(int depth_8888) {
    static const struct { uint32_t base, stride; } surfaces[] = {
        { 0x040CE000u, 512u }, { 0x04088000u, 480u }, { 0x04000000u, 512u },
        { 0x04044000u, 256u }, { 0x04110000u, 512u }, { 0x040CC000u, 64u },
        { 0x04060200u, 33u }, { 0x04062010u, 1u },
    };
    enum { N = sizeof surfaces / sizeof surfaces[0] };
    uint32_t want_first[N], want_end[N];
    for (unsigned i = 0; i < N; i++) {
        uint32_t lo = UINT32_MAX, hi = 0u;
        for (uint32_t p = 0; p < surfaces[i].stride * 272u; p++) {
            uint32_t a = sr_vram_cpu_address((surfaces[i].base + 2u * p) | (depth_8888 ? 0x600000u : 0x200000u));
            if (a < lo) lo = a;
            if (a > hi) hi = a;
        }
        uint32_t first = 0u, end = 0u;
        expect(ge_zbuf_guest_span_bounds(surfaces[i].base, surfaces[i].stride, depth_8888, &first, &end),
               "zbuf_span", "a supported depth surface had no span");
        expect(first <= lo && lo - first <= 1u && end >= hi + 2u && end - (hi + 2u) <= 1u,
               "zbuf_span", "the span misses the bounds of the surface");
        want_first[i] = first;
        want_end[i] = end;
    }
    for (unsigned round = 0; round < 5u; round++) {
        for (unsigned k = 0; k < N; k++) {
            unsigned i = (k * 5u + round) % N;
            uint32_t first = 0u, end = 0u;
            int ok = ge_zbuf_guest_span_bounds(surfaces[i].base, surfaces[i].stride, depth_8888, &first, &end);
            expect(ok && first == want_first[i] && end == want_end[i], "zbuf_span",
                   "a repeated query returned another surface's span");
            uint32_t ignored_first, ignored_end;
            expect(!ge_zbuf_guest_span_bounds(surfaces[i].base, 513u, depth_8888, &ignored_first, &ignored_end),
                   "zbuf_span", "a stride above 512 was accepted after a query for the same base");
        }
    }
}

static void test_ge_vram_cpu_visibility(void) {
    build_vram_depth_list_at(0x0CC000u);
    expect(ge_run_list(LIST_VRAM_DEPTH, 0) == 0, "vram_depth", "depth list did not reach END");

    static const struct {
        unsigned x, y;
        uint16_t z;
    } points[] = {
        { 0u, 0u, 0x1111u },
        { 64u, 8u, 0x2222u },
        { 200u, 100u, 0x3333u },
    };
    const uint32_t zbase = 0x040CC000u;
    for (size_t i = 0; i < sizeof points / sizeof points[0]; i++) {
        uint32_t linear = (points[i].y * 512u + points[i].x) * 2u;
        uint32_t alias_linear = (zbase | 0x00600000u) + linear;
        uint32_t stored = sr_vram_cpu_address(alias_linear);
        char detail[112];
        snprintf(detail, sizeof detail, "swizzled depth at x=%u y=%u",
                 points[i].x, points[i].y);
        expect(MEM_R16(stored) == points[i].z, "vram_depth", detail);
        snprintf(detail, sizeof detail, "linear mirror depth at x=%u y=%u",
                 points[i].x, points[i].y);
        expect(MEM_R16(alias_linear) == points[i].z, "vram_depth", detail);
    }
    uint32_t clear_linear = (200u * 512u + 300u) * 2u;
    expect(MEM_R16(sr_vram_cpu_address(0x046CC000u + clear_linear)) == 0u &&
           MEM_R16(0x046CC000u + clear_linear) == 0u,
           "vram_depth", "GE depth clear is visible in the base and linear mirror views");
    expect(MEM_R32(0x04100000u + (200u * 512u + 300u) * 4u) == 0xFF646464u,
           "vram_color", "CPU load after the software GE clear sees the linear colour row");

    /* A load restores the software copy too. Its first word must still track stores
     * through the linear depth view (PSP-VRAM-MIRROR-001). */
    SrStateIo saved = {0};
    ge_state_walk(&saved);
    ge_zbuf_invalidate_guest_span(zbase + 0x2040u, 4u);
    SrStateIo loaded = {.loading = 1, .in = saved.out, .in_len = saved.out_len};
    ge_state_walk(&loaded);
    free(saved.out);
    MEM_W32(zbase + 0x00200000u, 0xABCD1234u);
    const uint16_t *z = ge_zbuf_ptr();
    expect(!saved.failed && !loaded.failed && z && z[0] == 0x1234u && z[1] == 0xABCDu,
           "vram_depth", "a word store after a load replaces both depth values");

    MEM_W16(zbase + 0x2040u, 0xFFFFu);
    uint32_t color_addr = 0x04100000u + (2u * 512u + 2u) * 4u;
    MEM_W32(color_addr, 0xFF112233u);
    build_vram_cpu_write_list();
    expect(ge_run_list(LIST_VRAM_CPU_WRITE, 0) == 0,
           "vram_cpu_write", "post-store GE list did not reach END");
    expect(MEM_R16(zbase + 0x2040u) == 0x4444u,
           "vram_cpu_write", "next GE depth test observes the CPU-written depth value");
    expect(MEM_R32(color_addr) == 0xFF102030u,
           "vram_cpu_write", "next GE logic-op draw observes the CPU-written color value");

    /* zbp 0x0cc040 (bit 6 set) is still refused: the PSP wrote no depth there (2026-10-21). zbp 0x0ce000
     * (bit 13 set) is measured and accepted, so the depth-tested draw runs. */
    static const uint32_t ambiguous_zbp[] = { 0x0CC040u, 0x0CE000u };
    for (size_t i = 0; i < sizeof ambiguous_zbp / sizeof ambiguous_zbp[0]; i++) {
        uint32_t color_pixel = 0x04100000u + (20u * 512u + 20u) * 4u;
        MEM_W32(color_pixel, 0xFFABCDEFu);
        build_vram_ambiguous_depth_list(ambiguous_zbp[i],
                                        VRAM_TEST_VERTS + 0x300u + (uint32_t)i * 32u);
        expect(ge_run_list(LIST_VRAM_AMBIGUOUS, 0) == 0,
               "vram_depth_boundary", "ambiguous depth list did not reach END");
        if (ambiguous_zbp[i] == 0x0CC040u)
            expect(MEM_R32(color_pixel) == 0xFFABCDEFu,
                   "vram_depth_boundary", "bit-6 depth placement rejects the whole depth-tested primitive");
        else
            expect(MEM_R32(color_pixel) == 0xFF010203u,
                   "vram_depth_boundary", "bit-13 depth placement runs the depth-tested primitive (PSP-measured)");
    }
}

/* The colour target's pixels are read and written in place when that is exactly what the
 * guest accessors would do, and through the accessors otherwise. A depth-tested full-screen
 * sprite into a target clear of the depth surface takes no accessor call at all (each one
 * cost about 3000 host cycles); a target that overlaps the depth surface keeps every access
 * on the accessor path, so the software depth is still written back before it is read. */
#define LIST_FB_DIRECT 0x08116000u
#define LIST_MATRIX_CURSOR 0x08117000u
static void test_ge_fb_direct_access(void) {
    static const uint32_t through16 = (7u << 2) | (2u << 7) | (1u << 23);
    uint32_t vertex = VRAM_TEST_VERTS + 0x400u;
    uint32_t sprite = vertex;
    vertex = depth_test_vertex(vertex, 0u, 0u, 0x5555u, 0xFF405060u);
    (void)depth_test_vertex(vertex, 480u, 272u, 0x5555u, 0xFF405060u);
    s_pc = LIST_FB_DIRECT;
    W(0x10, 0x080000u);
    W(0x9C, 0x00000000u);                /* colour base: 0x04000000 */
    W(0x9D, 512u);
    W(0xD2, 3u);                         /* 8888 */
    W(0x9E, 0x110000u);                  /* depth base: 0x04110000, clear of the colour */
    W(0x9F, 512u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0x23, 1u);                         /* depth test enabled */
    W(0xDE, 1u);                         /* always pass */
    W(0x21, 1u);                         /* blending enabled */
    W(0xDF, 0x000032u);                  /* src alpha, one minus src alpha, add */
    W(0x28, 0u);
    W(0xD3, 0u);
    W(0x12, through16);
    prim(6u, 2u, sprite);
    W(0x0C, 0u);

    unsigned long long direct0, accessor0, direct1, accessor1;
    ge_fb_access_counts(&direct0, &accessor0);
    expect(ge_run_list(LIST_FB_DIRECT, 0) == 0, "fb_direct", "list did not reach END");
    ge_fb_access_counts(&direct1, &accessor1);
    expect(direct1 - direct0 >= 480ull * 272ull * 2ull, "fb_direct",
           "every pixel's read and write of a target clear of depth is made in place");
    expect(accessor1 == accessor0, "fb_direct",
           "a target clear of depth takes no guest-accessor call");
    expect((MEM_R32(0x04000000u + (100u * 512u + 200u) * 4u) & 0x00FFFFFFu) == 0x00405060u,
           "fb_direct", "the in-place store is what the CPU then reads");
    uint32_t linear = (100u * 512u + 200u) * 2u;
    expect(MEM_R16(sr_vram_cpu_address(0x04710000u + linear)) == 0x5555u,
           "fb_direct", "the depth written beside the in-place colour reaches guest VRAM");

    /* build_vram_depth_list_at(0x0CC000): its depth surface runs past 0x04100000, the start
     * of its colour target, so those colour accesses must stay on the accessor path. */
    build_vram_depth_list_at(0x0CC000u);
    ge_fb_access_counts(&direct0, &accessor0);
    expect(ge_run_list(LIST_VRAM_DEPTH, 0) == 0, "fb_direct_overlap", "list did not reach END");
    ge_fb_access_counts(&direct1, &accessor1);
    expect(accessor1 > accessor0, "fb_direct_overlap",
           "colour accesses that overlap the depth surface keep the accessor path");
}

/* RGB-only clears (#3492). fill_sprite writes an eligible one in place (fill_rect_clear_rgb8888)
 * and composes every other one pixel by pixel; both must leave the bytes and counts the
 * composition gives. Each scenario seeds the first four rows of its target, clears the 2x2
 * pixels (1..2, 1..2) with colour writes on and alpha writes off, and checks every seeded byte:
 * each cleared pixel takes the sprite's RGB and keeps its own alpha, and nothing else changes.
 * The others pin the rules that send a clear back to the composition: an armed last-writer
 * probe sees each store, a colour mask keeps its component, dithering moves the colour, a
 * scissor clips the rectangle's last or first corner, a 16-bit target keeps 16-bit pixels,
 * and a dirty depth surface that overlaps the second row is written back before that row's
 * colour store and dropped after it, so a later write-back cannot restore the old bytes.
 * Two more run the in-place clear at colour strides 513 and 1024, above the 512 drawable
 * columns: each row starts one full stride after the last, and the padding columns past 512
 * in every seeded row keep their bytes. */
enum {
    RGB_CLEAR, RGB_CLEAR_WATCHED, RGB_CLEAR_MASKED, RGB_CLEAR_DITHERED, RGB_CLEAR_CLIPPED,
    RGB_CLEAR_CLIPPED_LOW, RGB_CLEAR_5551, RGB_CLEAR_STRIDE_513, RGB_CLEAR_STRIDE_1024,
    RGB_CLEAR_DEPTH_ALIAS, RGB_CLEAR_SCENARIOS
};

static void test_ge_rgb_only_clear(void) {
    static const char *const names[RGB_CLEAR_SCENARIOS] = {
        "rgb_clear", "rgb_clear_watched", "rgb_clear_masked", "rgb_clear_dithered",
        "rgb_clear_clipped", "rgb_clear_clipped_low", "rgb_clear_5551", "rgb_clear_stride_513",
        "rgb_clear_stride_1024", "rgb_clear_depth_alias",
    };
    const uint32_t color = 0x80775533u;           /* r 0x33, g 0x55, b 0x77, alpha 0x80 */
    const uint32_t rgb_mask = 0x0000FF00u;
    const uint32_t sprite = VRAM_TEST_VERTS + 0x500u;
    uint32_t vertex = depth_test_vertex(sprite, 1u, 1u, 0u, color);
    (void)depth_test_vertex(vertex, 3u, 3u, 0u, color);
    const int old_twin = ge_twin_mode();
    ge_twin_set_mode(0);
    extern unsigned long g_list_writes, g_list_nonblack, g_list_clearpx;

    for (unsigned i = 0; i < RGB_CLEAR_SCENARIOS; i++) {
        const char *scenario = names[i];
        const uint32_t stride = i == RGB_CLEAR_STRIDE_513 ? 513u : i == RGB_CLEAR_STRIDE_1024 ? 1024u : 512u;
        /* The alias target sits 0x1000 below the depth surface at 0x04110000 (zbw 512, whose
         * span starts there), so row 1 is clear of it and row 2 inside it. */
        const uint32_t fb = i == RGB_CLEAR_DEPTH_ALIAS ? 0x0410F000u : 0x04000000u;
        const uint32_t mask = i == RGB_CLEAR_MASKED ? rgb_mask : 0u;
        const int wide = i != RGB_CLEAR_5551;
        /* The first and last cleared column and row. */
        const unsigned lo = i == RGB_CLEAR_CLIPPED_LOW ? 2u : 1u, hi = i == RGB_CLEAR_CLIPPED ? 1u : 2u;
        const unsigned cleared = (hi - lo + 1u) * (hi - lo + 1u);
        const int add = i == RGB_CLEAR_DITHERED ? 3 : 0;          /* every dither matrix entry */
        /* The first four rows of the target, padding included, at the widest stride. */
        uint8_t expected[4u * 1024u * 4u];
        const size_t window = 4u * stride * 4u;
        for (unsigned b = 0; b < window; b++)
            expected[b] = (uint8_t)(0x5Au ^ (b * 37u) ^ (b >> 7));
        memcpy(SR_HOST(fb), expected, window);
        const int r = 0x33 + add, g = 0x55 + add, bl = 0x77 + add;
        for (unsigned y = lo; y <= hi; y++) {
            for (unsigned x = lo; x <= hi; x++) {
                if (wide) {
                    uint32_t old;
                    memcpy(&old, expected + 4u * (y * stride + x), 4);
                    const uint32_t rgb = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)bl << 16);
                    const uint32_t value = (old & (0xFF000000u | mask)) | (rgb & ~mask);
                    memcpy(expected + 4u * (y * stride + x), &value, 4);
                } else {
                    uint16_t old;
                    memcpy(&old, expected + 2u * (y * stride + x), 2);
                    const uint16_t value = (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((bl >> 3) << 10) |
                                                      (old & 0x8000u));
                    memcpy(expected + 2u * (y * stride + x), &value, 2);
                }
            }
        }
        s_pc = LIST_FB_DIRECT;
        W(0x10, 0x080000u);
        W(0x9C, fb & 0x00FFFFFFu);
        W(0x9D, stride);
        W(0xD2, wide ? 3u : 1u);                                  /* 8888, or 5551 */
        W(0xD4, i == RGB_CLEAR_CLIPPED_LOW ? (2u << 10) | 2u : 0u);
        W(0xD5, i == RGB_CLEAR_CLIPPED ? (1u << 10) | 1u : (271u << 10) | 479u);
        W(0x23, 0u);
        W(0x20, i == RGB_CLEAR_DITHERED ? 1u : 0u);               /* dithering */
        for (uint32_t row = 0; row < 4u; row++)
            W(0xE2 + row, i == RGB_CLEAR_DITHERED ? 0x3333u : 0u);
        W(0xE8, mask);
        W(0xE9, 0u);
        if (i == RGB_CLEAR_DEPTH_ALIAS) {
            W(0x9E, 0x110000u);
            W(0x9F, 512u);
        }
        W(0x12, (7u << 2) | (2u << 7) | (1u << 23));
        /* Clear mode with colour writes; the alias scenario also clears depth, which leaves
         * the depth surface installed and dirty when the colour pixels are written. */
        W(0xD3, i == RGB_CLEAR_DEPTH_ALIAS ? 0x501u : 0x101u);
        prim(6u, 2u, sprite);
        W(0xD3, 0u);
        W(0x20, 0u);
        W(0x0C, 0u);

        const uint32_t first = fb + (stride + 1u) * 4u;
        s_clear_watch_addr = i == RGB_CLEAR_WATCHED ? first : 0u;
        s_clear_watch_writes = 0;
        s_clear_watch_value = 0;
        sr_set_last_writer_enabled(s_clear_watch_addr != 0u);
        unsigned long long direct0, accessor0, direct1, accessor1;
        const unsigned long pixels0 = g_ge_pixels;
        ge_fb_access_counts(&direct0, &accessor0);
        expect(ge_run_list(LIST_FB_DIRECT, 0) == 0, scenario, "clear list did not reach END");
        ge_fb_access_counts(&direct1, &accessor1);
        sr_set_last_writer_enabled(0);
        s_clear_watch_addr = 0;
        /* A depth surface still installed and dirty would be written back here, over the
         * second row's new colour. */
        expect(ge_zbuf_materialize_current(), scenario, "depth write-back failed");
        expect(memcmp(SR_HOST(fb), expected, window) == 0, scenario,
               "the clear wrote other bytes than the composition gives");
        expect(g_list_writes == cleared && g_list_nonblack == cleared && g_list_clearpx == cleared &&
               g_ge_pixels - pixels0 == cleared,
               scenario, "the clear did not count each written pixel once");
        /* Each cleared pixel is one load and one store of the colour target. */
        const unsigned long long direct = direct1 - direct0, accessor = accessor1 - accessor0;
        if (i == RGB_CLEAR_WATCHED)
            expect(direct == 0u && accessor == 2u * cleared, scenario,
                   "a watched clear bypassed the guest accessors");
        else if (i == RGB_CLEAR_DEPTH_ALIAS)
            /* Pixel (1, 2) is the first access inside the dirty surface: it takes the
             * accessors, which write the depth back and drop it, and (2, 2) is then direct. */
            expect(direct == 2u * cleared - 2u && accessor == 2u, scenario,
                   "a colour access inside the dirty depth surface did not take the accessors");
        else
            expect(direct == 2u * cleared && accessor == 0u, scenario,
                   "an unobserved clear did not stay in place");
        expect(s_clear_watch_writes == (i == RGB_CLEAR_WATCHED ? cleared : 0u), scenario,
               "the clear bypassed the last-writer observer");
        if (i == RGB_CLEAR_WATCHED) {
            uint32_t composed;
            memcpy(&composed, expected + 4u * (stride + 1u), 4);
            expect(s_clear_watch_value == composed, scenario,
                   "the last-writer observer did not receive the composed pixel");
        }
    }
    ge_twin_set_mode(old_twin);
}

/* With the host twin on (#2050), an RGB-only clear is composed pixel by pixel, so the twin
 * takes every cleared pixel. A dithered sprite leaves the guest's pixels C + 3 and the twin's
 * C; a clear to exactly C + 3 writes the same guest bytes, and the twin must then show C + 3,
 * not its old C, whose witness those bytes still match. */
static void test_ge_rgb_clear_twin(void) {
    const char *scenario = "rgb_clear_twin";
    const uint32_t fb = 0x04000000u, stride = 512u;
    /* Alpha stays 0: the seeded pixels hold 0 and neither list writes alpha. */
    const uint32_t twin_before = 0x00404040u, dithered = 0x00434343u;
    const int old_twin = ge_twin_mode();
    if (ge_twin_set_mode(1) != 1) {
        expect(0, scenario, "the host twin did not turn on");
        ge_twin_set_mode(old_twin);
        return;
    }
    memset(SR_HOST(fb), 0, 4u * stride * 4u);
    const uint32_t sprite = VRAM_TEST_VERTS + 0x600u, clear = VRAM_TEST_VERTS + 0x680u;
    uint32_t vertex = depth_test_vertex(sprite, 1u, 1u, 0u, twin_before);
    (void)depth_test_vertex(vertex, 3u, 3u, 0u, twin_before);
    vertex = depth_test_vertex(clear, 1u, 1u, 0u, dithered);
    (void)depth_test_vertex(vertex, 3u, 3u, 0u, dithered);

    for (int pass = 0; pass < 2; pass++) {
        s_pc = LIST_FB_DIRECT;
        W(0x10, 0x080000u);
        W(0x9C, fb & 0x00FFFFFFu);
        W(0x9D, stride);
        W(0xD2, 3u);
        W(0xD4, 0u);
        W(0xD5, (271u << 10) | 479u);
        for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
        W(0xE8, 0u);
        W(0xE9, 0u);
        W(0x12, (7u << 2) | (2u << 7) | (1u << 23));
        if (pass == 0) {
            W(0x20, 1u);
            for (uint32_t row = 0; row < 4u; row++) W(0xE2 + row, 0x3333u);   /* +3 everywhere */
            prim(6u, 2u, sprite);
            W(0x20, 0u);
        } else {
            W(0xD3, 0x101u);
            prim(6u, 2u, clear);
            W(0xD3, 0u);
        }
        W(0x0C, 0u);
        expect(ge_run_list(LIST_FB_DIRECT, 0) == 0, scenario, "list did not reach END");
        uint32_t guest, shown[4] = { 0 };
        memcpy(&guest, SR_HOST(fb + 4u * (2u * stride + 2u)), 4);
        expect(guest == dithered, scenario, "the guest pixel is not the dithered colour");
        expect(ge_twin_present_row(fb, 3, stride, 2, shown, 4) && shown[1] == shown[2],
               scenario, "the twin row was not presented");
        if (pass == 0)
            expect(shown[2] == twin_before, scenario, "the twin did not keep the undithered colour");
        else
            expect(shown[2] == dithered, scenario, "the twin kept its colour from before the clear");
    }
    ge_twin_set_mode(old_twin);
}

static uint16_t raw_depth_word(uint32_t address) {
    uint16_t value;
    memcpy(&value, SR_HOST(address), sizeof value);
    return value;
}

/* A dirty depth owner flushes on intersection with its half-open XOR span. Rebinding to a
 * different base and stride must drop the old span, including when adopting a linear depth
 * buffer externally. A CPU mirror write must invalidate and reload the installed owner. */
static void test_ge_zbuf_installed_span(void) {
    const char *scenario = "zbuf_installed_span";
    const uint32_t a = 0x04060018u, b = 0x04160018u;
    const uint32_t word_a = a ^ 0x2040u, word_b = b ^ 0x2040u;
    const GeState seed = { .zbp = a, .zbw = 256u };
    static const uint16_t seed_depth[272u * 512u];
    ge_replay_restore(&seed, seed_depth);
    MEM_W16(word_a, 0x1280u);
    MEM_W16(word_a + 2u, 0u);
    MEM_W16(word_b, 0x3490u);

    uint16_t *depth = ge_zbuf_ptr();
    expect(depth && depth[0] == 0x1280u, scenario, "initial depth owner did not load");
    if (!depth) return;
    depth[0] = 0x56A0u;
    ge_zbuf_note_external_write();

    uint32_t first = 0, end = 0;
    if (!ge_zbuf_guest_span_bounds(a, 256u, 0, &first, &end)) {
        expect(0, scenario, "fixture depth span was refused");
        return;
    }
    sr_ge_vram_read_prepare(first, 0);
    sr_ge_vram_read_prepare(first - 1u, 1u);
    sr_ge_vram_read_prepare(end, 2u);
    expect(g_sr_vram_read_pending && raw_depth_word(word_a) == 0x1280u, scenario,
           "an empty or touching range flushed the depth owner");
    sr_ge_vram_read_prepare(first - 1u, 2u);
    expect(!g_sr_vram_read_pending && raw_depth_word(word_a) == 0x56A0u, scenario,
           "a range intersecting the first byte did not flush depth");

    GeState *live = ge_state_ptr();
    depth[1] = 0xABCDu;
    ge_zbuf_note_external_write();
    live->zbw = 128u;
    ge_state_note_external_write();
    depth = ge_zbuf_ptr();
    expect(depth && raw_depth_word(word_a + 2u) == 0xABCDu, scenario,
           "changing only the stride did not flush the old depth owner");
    live->zbp = b;
    ge_state_note_external_write();
    depth = ge_zbuf_ptr();
    expect(depth && depth[0] == 0x3490u, scenario, "depth owner did not reload after rebind");
    if (!depth) return;
    /* Mark the rebound depth owner dirty through the rasterizer. Calling external-write
     * adoption here would publish a new span and hide a broken normal rebind. */
    const uint32_t sprite = VRAM_TEST_VERTS + 0x580u;
    uint32_t vertex = depth_test_vertex(sprite, 0u, 0u, 0x78B0u, 0u);
    (void)depth_test_vertex(vertex, 1u, 1u, 0x78B0u, 0u);
    s_pc = LIST_FB_DIRECT;
    W(0x10, 0x080000u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0xE7, 0u);
    W(0x12, (7u << 2) | (2u << 7) | (1u << 23));
    W(0xD3, 0x401u);
    prim(6u, 2u, sprite);
    W(0xD3, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_FB_DIRECT, 0) == 0 && depth[0] == 0x78B0u, scenario,
           "the depth-only clear did not dirty the rebound owner");
    sr_ge_vram_read_prepare(word_a, 2u);
    expect(raw_depth_word(word_b) == 0x3490u && g_sr_vram_read_pending, scenario,
           "a read of the old owner's span flushed the rebound owner");

    /* #6176, rtt-rows-random 92. A bulk colour write between depth clears owns
     * the adjacent word (depth address XOR from PSP-VRAM-MIRROR-001). */
    const uint16_t colour = 0xB5A3u;
    sr_ge_vram_write_prepare(word_b + 2u, sizeof colour);
    memcpy(SR_HOST(word_b + 2u), &colour, sizeof colour);
    sr_gpu_vram_dirty(word_b + 2u, sizeof colour);
    expect(ge_run_list(LIST_FB_DIRECT, 0) == 0 && MEM_R16(word_b) == 0x78B0u &&
           MEM_R16(word_b + 2u) == colour, scenario, "depth write-back replaced newer colour");

    MEM_W16(b + 0x00200000u, 0x9AC0u);
    depth = ge_zbuf_ptr();
    expect(depth && depth[0] == 0x9AC0u && raw_depth_word(word_b) == 0x9AC0u, scenario,
           "the mirrored CPU write did not invalidate and reload the rebound owner");

    live->zbp = a;
    live->zbw = 256u;
    ge_state_note_external_write();
    ge_zbuf_note_external_write();
    sr_ge_vram_read_prepare(word_b, 2u);
    expect(g_sr_vram_read_pending && raw_depth_word(word_a) == 0x56A0u, scenario,
           "external adoption kept the old owner's span");
    expect(MEM_R16(a + 0x00200000u) == 0x9AC0u && !g_sr_vram_read_pending, scenario,
           "the adopted depth layout did not publish the linear depth data");
}

/* ge.c loads and writes back a depth surface in runs of up to 16 or 32 pixels. Every pixel
 * must still be the word at its own address, also where a row or the surface starts
 * inside a 64-byte block and where the stride is no multiple of 32, and no other byte may change. */
static void test_ge_zbuf_row_runs(int depth_8888) {
    const char *scenario = "zbuf_row_runs";
    static const struct { uint32_t base, stride; } surfaces[] = {
        { 0x04060000u, 512u }, { 0x04060010u, 512u }, { 0x04060030u, 500u }, { 0x04060020u, 33u }, { 0x04062000u, 1u },
        { 0x04060010u, 33u },
    };
    static const uint16_t seed_depth[272u * 512u];
    static uint8_t want[0x48000u];
    const uint32_t lo = 0x04060000u;
    for (unsigned i = 0; i < sizeof surfaces / sizeof surfaces[0]; i++) {
        const uint32_t base = surfaces[i].base, stride = surfaces[i].stride;
        const GeState seed = { .zbp = base, .zbw = stride, .fbfmt = depth_8888 ? 3u : 0u };
        ge_replay_restore(&seed, seed_depth);
        uint32_t word = 0x9E3779B9u;
        for (uint32_t a = 0; a < sizeof want; a++) {
            word = word * 1664525u + 1013904223u;
            want[a] = (uint8_t)(word >> 24);
        }
        memcpy(SR_HOST(lo), want, sizeof want);
        uint16_t *depth = ge_zbuf_ptr();
        expect(depth != NULL, scenario, "the surface was refused");
        if (!depth) return;
        uint32_t wrong = 0;
        for (uint32_t p = 0; p < stride * 272u; p++) {
            const uint32_t view = seed.fbfmt == 3u ? 0x00600000u : 0x00200000u;
            const uint32_t at = sr_vram_cpu_address((base + 2u * p) | view) - lo;
            uint16_t value;
            memcpy(&value, want + at, sizeof value);
            wrong += depth[p] != value;
            depth[p] = value = (uint16_t)(p * 40503u + i);
            memcpy(want + at, &value, sizeof value);
        }
        expect(wrong == 0u, scenario, "a pixel was not loaded from its own address");
        ge_zbuf_note_external_write();
        expect(ge_zbuf_materialize_current() && memcmp(SR_HOST(lo), want, sizeof want) == 0, scenario,
               "the write-back did not put each pixel at its own address, or changed another byte");
    }
}

/* A 256-wide depth buffer at VRAM offset 0x1E0000: its 256 rows end exactly where VRAM ends (#5670;
 * a PSP-3000 draws with it as with one at 0x1C0000). A tested sprite is drawn in every row the
 * buffer has and stores its depth there; a farther one drawn over it fails the test. A tested pixel
 * in a row past the buffer is dropped, and nothing is stored past the end of VRAM. Before, every
 * draw with the depth test on was dropped. */
static void test_ge_zbuf_near_vram_end(void) {
    const char *scenario = "zbuf_near_vram_end";
    const uint32_t fb = 0x04100000u, zb = 0x041E0000u, stride = 256u;
    const uint32_t near_color = 0xFF112233u, far_color = 0xFF445566u;
    const uint32_t sprite = VRAM_TEST_VERTS + 0x700u;
    memset(SR_HOST(fb), 0, stride * 272u * 4u);
    sr_gpu_vram_dirty(fb, stride * 272u * 4u);
    memset(SR_HOST(zb), 0, 0x20000u);
    ge_zbuf_invalidate_guest_span(zb, 0x20000u);
    /* Rows 256 to 271 would lie here (their address XOR 0x2040), in bytes no guest address reads:
     * a pattern shows any store, one of zero included. */
    static uint8_t past_before[0x4000], past_seed[sizeof past_before];
    uint8_t *const beyond = (uint8_t *)SR_HOST_LINEAR(0x04200000u);
    memcpy(past_before, beyond, sizeof past_before);
    memset(past_seed, 0xA5, sizeof past_seed);
    memcpy(beyond, past_seed, sizeof past_seed);
    uint32_t vertex = depth_test_vertex(sprite, 0u, 250u, 0x2000u, near_color);
    vertex = depth_test_vertex(vertex, 8u, 272u, 0x2000u, near_color);
    vertex = depth_test_vertex(vertex, 4u, 250u, 0x1000u, far_color);
    (void)depth_test_vertex(vertex, 12u, 272u, 0x1000u, far_color);
    s_pc = LIST_FB_DIRECT;
    W(0x10, 0x080000u);
    W(0x9C, fb & 0x00FFFFFFu);
    W(0x9D, stride);
    W(0xD2, 3u);
    W(0x9E, zb & 0x00FFFFFFu);
    W(0x9F, stride);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 255u);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0xD3, 0u);
    W(0xE7, 0u);
    W(0xE8, 0u);
    W(0xE9, 0u);
    W(0x23, 1u);
    W(0xDE, 7u);                                                /* greater or equal */
    W(0x12, (7u << 2) | (2u << 7) | (1u << 23));
    prim(6u, 2u, sprite);
    prim(6u, 2u, sprite + 24u);
    W(0x23, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_FB_DIRECT, 0) == 0, scenario, "list did not reach END");
    unsigned rows = 0, past = 0;
    for (uint32_t y = 250u; y < 272u; y++) {
        const uint32_t left = MEM_R32(fb + (y * stride + 5u) * 4u) & 0x00FFFFFFu;
        const uint32_t right = MEM_R32(fb + (y * stride + 9u) * 4u) & 0x00FFFFFFu;
        if (y < 256u)
            rows += left == (near_color & 0x00FFFFFFu) && right == (far_color & 0x00FFFFFFu) &&
                    MEM_R16((zb | 0x00600000u) + (y * stride + 5u) * 2u) == 0x2000u &&
                    MEM_R16((zb | 0x00600000u) + (y * stride + 9u) * 2u) == 0x1000u;
        else
            past += left == 0u && right == 0u;
    }
    expect(rows == 6u, scenario, "a row inside the depth buffer was not drawn and stored as tested");
    expect(past == 16u, scenario, "a tested pixel past the depth buffer's last row was drawn");
    expect(memcmp(beyond, past_seed, sizeof past_seed) == 0, scenario,
           "a depth word was stored past the end of VRAM");
    memcpy(beyond, past_before, sizeof past_before);
}

/* Immediate-mode vertices arrive as VSCX/VSCY/VSCZ/VTCS/VTCT/VTCQ/VCV/VFC/VSCV
 * register writes followed by a VAP submit. VAP bit 10:8 names PRIM type 0-6,
 * or 7 to continue the previous stream; bits 23:11 carry the primitive flags
 * replicated from the through-mode front end. This list exercises every type,
 * keep-previous submission, the flush caused by starting another primitive, and
 * the flush caused by a non-vertex command. */
#define IMMEDIATE_FB 0x04160000u

static unsigned s_hook_prims;
static GeVtx s_hook_last_tri_c;   /* third vertex of the last triangle a hook took */
static int hook_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp);
static int hook_sprite(const GeVtx *a, const GeVtx *b, int persp);
static int hook_line(const GeVtx *a, const GeVtx *b, int persp);
static int hook_point(const GeVtx *a, int persp);
static void hook_flush(const char *reason);
static void hook_vram_dirty(uint32_t addr, uint32_t bytes);

static uint32_t immediate_coord(int value) {
    return 0x8000u + (uint32_t)value * 16u;
}

static void immediate_vertex(uint32_t type, int x, int y) {
    W(0xF0, immediate_coord(x));   /* VSCX */
    W(0xF1, immediate_coord(y));   /* VSCY */
    W(0xF2, 0u);                  /* VSCZ */
    W(0xF7, (type << 8) | 0xFFu); /* VAP: primitive type, opaque alpha */
}

static uint32_t immediate_pixel(unsigned x, unsigned y) {
    return IMMEDIATE_FB + (y * 512u + x) * 4u;
}

static void test_ge_immediate_mode(void) {
    static const struct {
        unsigned x, y;
        const char *name;
    } probes[] = {
        { 20u, 20u, "point" },
        { 50u, 30u, "line" },
        { 90u, 30u, "line_strip_first" },
        { 110u, 30u, "line_strip_second" },
        { 30u, 70u, "triangle" },
        { 170u, 70u, "triangle_strip_first" },
        { 180u, 70u, "triangle_strip_second" },
        { 270u, 70u, "triangle_fan_first" },
        { 280u, 70u, "triangle_fan_second" },
        { 350u, 70u, "sprite" },
    };
    const uint32_t sentinel = 0xA5A5A5A5u;
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++)
        MEM_W32(immediate_pixel(probes[i].x, probes[i].y), sentinel);

    s_pc = LIST_IMMEDIATE;
    W(0x10, 0x080000u);                    /* BASE */
    W(0x13, 0u);                           /* OFFSETADDR */
    W(0x9C, IMMEDIATE_FB & 0x00FFFFFFu);   /* FRAMEBUFPTR */
    W(0x9D, 512u);                         /* FRAMEBUFWIDTH */
    W(0xD2, 3u);                           /* PIXFORMAT 8888 */
    W(0xD4, 0u);                           /* SCISSOR1 */
    W(0xD5, (271u << 10) | 479u);          /* SCISSOR2 */
    W(0x1E, 0u);                           /* texture off */
    W(0x23, 0u);                           /* depth test off */
    W(0xDB, 0u);                           /* alpha test off */
    W(0xDC, 0u);                           /* stencil off */
    W(0xDF, 0u);                           /* blend off */
    W(0xE6, 0u);                           /* logic op off */
    W(0xE8, 0u);                           /* colour mask open */
    W(0xE9, 0u);                           /* alpha mask open */
    W(0xD3, 0u);                           /* not clear mode */
    W(0x12, 1u << 23);                     /* through-position type */
    W(0xF2, 0u);                           /* VSCZ */
    W(0xF6, 0x00FFFFFFu);                  /* VCV: white */
    W(0xF8, 255u);                         /* VFC */

    immediate_vertex(0u, 20, 20);          /* point */
    immediate_vertex(1u, 40, 30);          /* independent line */
    immediate_vertex(7u, 60, 30);
    immediate_vertex(2u, 80, 30);          /* line strip, flushed by type change */
    immediate_vertex(7u, 100, 30);
    immediate_vertex(7u, 120, 30);
    immediate_vertex(3u, 20, 60);          /* triangle, auto-flushed at 3 vertices */
    immediate_vertex(7u, 60, 60);
    immediate_vertex(7u, 20, 100);
    immediate_vertex(4u, 160, 60);         /* triangle strip, flushed by NOP */
    immediate_vertex(7u, 200, 60);
    immediate_vertex(7u, 160, 100);
    immediate_vertex(7u, 200, 100);
    W(0x00, 0u);                           /* NOP between strips */
    immediate_vertex(5u, 260, 60);         /* triangle fan, flushed by type change */
    immediate_vertex(7u, 300, 60);
    immediate_vertex(7u, 260, 100);
    immediate_vertex(7u, 300, 100);
    immediate_vertex(6u, 340, 60);         /* sprite, auto-flushed at 2 vertices */
    immediate_vertex(7u, 380, 90);
    W(0x0C, 0u);                           /* END */

    expect(ge_run_list(LIST_IMMEDIATE, 0) == 0, "immediate",
           "immediate-mode list did not reach END");
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        char detail[96];
        snprintf(detail, sizeof detail, "%s probe pixel was not drawn in white",
                 probes[i].name);
        expect((MEM_R32(immediate_pixel(probes[i].x, probes[i].y)) & 0x00FFFFFFu) ==
                   0x00FFFFFFu,
               "immediate", detail);
    }

    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = hook_tri;
    hooks.sprite = hook_sprite;
    hooks.line = hook_line;
    hooks.point = hook_point;
    hooks.flush = hook_flush;
    hooks.vram_dirty = hook_vram_dirty;
    unsigned hook_before = s_hook_prims;
    ge_set_gpu_hooks(&hooks);
    expect(ge_run_list(LIST_IMMEDIATE, 0) == 0, "immediate_gpu_hooks",
           "GPU-hook list did not reach END");
    ge_set_gpu_hooks(NULL);
    expect(s_hook_prims - hook_before == 10u, "immediate_gpu_hooks",
           "immediate primitives did not reach the GPU hook in command-list order");
}

/* The matrix cursors through ge_run_list: a 13-word upload fills its matrix, discards the
 * excess and leaves the cursor past the end; a cursor at the top of its range stays there and
 * every further word is discarded; NUMBER starts the next upload at 0 again. */
static void test_ge_matrix_cursors(void) {
    GeState *ge = ge_state_ptr();
    const struct {
        const char *name;
        uint32_t number, data;
        int *cursor;
        float *matrix;
        int words;
    } m[] = {
        { "bone", 0x2Au, 0x2Bu, &ge->bone_num, ge->bone, 96 },
        { "world", 0x3Au, 0x3Bu, &ge->world_num, ge->world, 12 },
        { "view", 0x3Cu, 0x3Du, &ge->view_num, ge->view, 12 },
        { "proj", 0x3Eu, 0x3Fu, &ge->proj_num, ge->proj, 16 },
        { "tgen", 0x40u, 0x41u, &ge->tgen_num, ge->tgen, 12 },
    };
    const uint32_t one = 0x3F8000u, two = 0x400000u;   /* 1.0f and 2.0f as float24 */
    const GeState saved = *ge;
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) {
        char detail[96];
        int bad = 0;
        s_pc = LIST_MATRIX_CURSOR;
        W(m[i].number, 0u);
        for (int w = 0; w < m[i].words; w++) W(m[i].data, one);
        W(m[i].data, two);                     /* the excess word */
        W(0x0C, 0u);                           /* END */
        expect(ge_run_list(LIST_MATRIX_CURSOR, 0) == 0, "matrix_cursor", "list did not reach END");
        for (int w = 0; w < m[i].words; w++) bad += m[i].matrix[w] != 1.0f;
        snprintf(detail, sizeof detail, "%s: an excess word is discarded, never wrapped", m[i].name);
        expect(bad == 0 && *m[i].cursor == m[i].words + 1, "matrix_cursor", detail);

        /* Close to the end of the cursor's range, as a list that never sends NUMBER again. */
        *m[i].cursor = INT_MAX - 1;
        s_pc = LIST_MATRIX_CURSOR;
        for (int w = 0; w < 4; w++) W(m[i].data, two);
        W(0x0C, 0u);                           /* END */
        expect(ge_run_list(LIST_MATRIX_CURSOR, 0) == 0, "matrix_cursor", "list did not reach END");
        for (int w = 0; w < m[i].words; w++) bad += m[i].matrix[w] != 1.0f;
        snprintf(detail, sizeof detail, "%s: the cursor stops at the top of its range", m[i].name);
        expect(bad == 0 && *m[i].cursor == INT_MAX, "matrix_cursor", detail);

        s_pc = LIST_MATRIX_CURSOR;
        W(m[i].number, 0u);
        W(m[i].data, two);
        W(0x0C, 0u);                           /* END */
        expect(ge_run_list(LIST_MATRIX_CURSOR, 0) == 0, "matrix_cursor", "list did not reach END");
        snprintf(detail, sizeof detail, "%s: NUMBER starts the next upload at 0", m[i].name);
        expect(m[i].matrix[0] == 2.0f && m[i].matrix[1] == 1.0f && *m[i].cursor == 1,
               "matrix_cursor", detail);
    }
    *ge = saved;
}

/* An immediate triangle strip keeps its previous two vertices across a command that is
 * not a vertex register: the vertex after it still completes a triangle (PPSSPP's software
 * renderer assembles each VAP as it arrives). VTCS/VTCT are normalized and reach the
 * through-mode raster path as texels of the level-0 size. */
static void test_ge_immediate_stream(void) {
    s_pc = LIST_IMMEDIATE_STREAM;
    W(0x12, 1u << 23);                     /* through-position type */
    W(0xB8, (5u << 8) | 6u);               /* TEXSIZE0: 64 x 32 */
    W(0xF3, 0x3F0000u);                    /* VTCS 0.5 */
    W(0xF4, 0x3E8000u);                    /* VTCT 0.25 */
    immediate_vertex(4u, 160, 160);        /* triangle strip */
    immediate_vertex(7u, 200, 160);
    immediate_vertex(7u, 160, 200);        /* first triangle */
    W(0xE8, 0u);                           /* a state command inside the strip */
    immediate_vertex(7u, 200, 200);        /* second triangle, from the kept pair */
    W(0x0C, 0u);                           /* END */

    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = hook_tri;
    hooks.sprite = hook_sprite;
    hooks.line = hook_line;
    hooks.point = hook_point;
    hooks.flush = hook_flush;
    hooks.vram_dirty = hook_vram_dirty;
    unsigned hook_before = s_hook_prims;
    ge_set_gpu_hooks(&hooks);
    expect(ge_run_list(LIST_IMMEDIATE_STREAM, 0) == 0, "immediate_stream",
           "immediate strip list did not reach END");
    ge_set_gpu_hooks(NULL);
    expect(s_hook_prims - hook_before == 2u, "immediate_stream",
           "a command inside an immediate strip dropped the strip's kept vertices");
    expect(s_hook_last_tri_c.u == 32.0f && s_hook_last_tri_c.v == 8.0f, "immediate_stream",
           "immediate texture coordinates were not scaled to level-0 texels");
}

/* ---- GPU backend stand-in (the hook contract src/rt/gpu_sdl3vk/ge_gpu.c fills) ---- */

static unsigned s_hook_flushes;
static int hook_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)a; (void)b; (void)persp;
    s_hook_last_tri_c = *c;
    s_hook_prims++;
    return 1;
}
static int hook_sprite(const GeVtx *a, const GeVtx *b, int persp) {
    (void)a; (void)b; (void)persp;
    s_hook_prims++;
    return 1;
}
static int hook_line(const GeVtx *a, const GeVtx *b, int persp) {
    (void)a; (void)b; (void)persp;
    s_hook_prims++;
    return 1;
}
static int hook_point(const GeVtx *a, int persp) {
    (void)a; (void)persp;
    s_hook_prims++;
    return 1;
}
static void hook_flush(const char *reason) {
    (void)reason;
    s_hook_flushes++;
}
static void hook_vram_dirty(uint32_t addr, uint32_t bytes) {
    (void)addr; (void)bytes;
}

/* ---- Checks ---- */

static int s_failures;
static unsigned s_scenarios, s_faults;

static void expect(int ok, const char *scenario, const char *what) {
    if (!ok) {
        s_failures++;
        fprintf(stderr, "FAIL %s: %s\n", scenario, what);
    }
}

/* ---- Black specular terms (#1296) ----
 *
 * light_vertex skips the half vector and power of a specular term where, in each channel, the
 * light's or the material's specular colour is zero, so the term adds +0. One lit triangle per
 * case through the production T&L, its lit vertex colours read at a backend stand-in: a red-only,
 * a green-only and a blue-only material specular (the skip must test every channel), the specular
 * colour from the vertex (MATERIALUPDATE bit 2) over a black register, and a black material
 * specular beside a lit diffuse colour. One case also reads g_ge_specular_skips, the terms skipped
 * (the output alone cannot show a skip that never happens): light 0 with a black specular beside
 * light 1 with a white one, where each vertex skips light 0's term and computes light 1's (3).
 * Last, a power that would be infinite: the normal (t, 0, t) with t = (1 + 2^-10) * 2^-72 has t * t
 * rounding in the subnormal range, so the normalized normal comes out longer than 1 and N.H is
 * about 1.001 against light (1, 0, 0); a 2^100 exponent must still give 1, as every power
 * at or above 1 does (ge_light_pow). ge-specular-skip-mutants requires each
 * SR_GE_SPECULAR_SKIP_MUTANT to fail here with its own message. */
#define LIST_SPECULAR  0x08140000u
#define SPECULAR_VERTS 0x08148000u

static GeVtx s_spec_vtx[3];
static unsigned s_spec_tris;
static int spec_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)persp;
    if (s_spec_tris++ == 0) { s_spec_vtx[0] = *a; s_spec_vtx[1] = *b; s_spec_vtx[2] = *c; }
    return 1;
}

typedef struct {
    const char *name;
    uint32_t mat_update, mat_diffuse, mat_specular, light_specular, vertex_color;
    float normal[3], light[3], coef;
    int r, g, b;        /* the lit colour of every vertex */
    int skips;          /* the terms the draw must skip, or -1: not checked */
    int light1;         /* 1: light 1 on too, directional along +z, specular light1_specular */
    uint32_t light1_specular;
} SpecCase;

static void spec_run(const SpecCase *k) {
    s_pc = LIST_SPECULAR;
    emit_setup();
    W(0x1D, 0);                                        /* no culling */
    W(0x50, 1);                                        /* gouraud */
    W(0x17, 1);                                        /* LIGHTINGENABLE */
    W(0x18, 1); W(0x19, (uint32_t)k->light1); W(0x1A, 0); W(0x1B, 0);  /* light 0, maybe 1 */
    W(0x5F, 1);                                        /* light 0 directional, diffuse + specular */
    W(0x63, f24(k->light[0])); W(0x64, f24(k->light[1])); W(0x65, f24(k->light[2]));
    W(0x8F, 0); W(0x90, 0xFFFFFF); W(0x91, k->light_specular);
    W(0x60, 1);                                        /* light 1 directional, diffuse + specular */
    W(0x66, f24(0.0f)); W(0x67, f24(0.0f)); W(0x68, f24(1.0f));
    W(0x92, 0); W(0x93, 0); W(0x94, k->light1_specular);
    W(0x53, k->mat_update);
    W(0x54, 0);                                        /* emissive */
    W(0x56, k->mat_diffuse);
    W(0x55, 0);                                        /* ambient */
    W(0x57, k->mat_specular);
    W(0x58, 0xFF);                                     /* material alpha */
    W(0x5B, f24(k->coef));
    W(0x5C, 0); W(0x5D, 0xFF);                         /* scene ambient black, alpha 255 */
    W(0x12, VT_TRANSFORM);
    static const float pos[3][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 0.0f, 1.0f } };
    for (uint32_t i = 0; i < 3u; i++) {
        uint32_t addr = SPECULAR_VERTS + i * VSTRIDE;
        float p[3] = { pos[i][0], pos[i][1], FRONT };
        memcpy(SR_HOST(addr), &k->vertex_color, 4);
        memcpy(SR_HOST(addr + 4u), k->normal, sizeof k->normal);
        memcpy(SR_HOST(addr + 16u), p, sizeof p);
    }
    prim(3, 3, SPECULAR_VERTS);
    W(0x17, 0);
    W(0x0F, 0);                                        /* FINISH */
    W(0x0C, 0);                                        /* END */

    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = spec_tri;
    hooks.flush = hook_flush;
    hooks.vram_dirty = hook_vram_dirty;
    s_spec_tris = 0;
    const unsigned long skips_before = g_ge_specular_skips;
    ge_set_gpu_hooks(&hooks);
    char scenario[64];
    snprintf(scenario, sizeof scenario, "specular_skip[%s]", k->name);
    expect(ge_run_list(LIST_SPECULAR, 0) == 0, scenario, "list did not reach END");
    ge_set_gpu_hooks(NULL);
    s_scenarios++;
    if (s_spec_tris != 1u) {
        expect(0, scenario, "the lit triangle did not reach the backend once");
        return;
    }
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        const GeVtx *v = &s_spec_vtx[i];
        if (v->r != k->r || v->g != k->g || v->b != k->b || v->a != 255) {
            fprintf(stderr, "specular_skip[%s]: vertex %d lit %d,%d,%d,%d, want %d,%d,%d,255\n",
                    k->name, i, v->r, v->g, v->b, v->a, k->r, k->g, k->b);
            bad = 1;
        }
    }
    expect(!bad, scenario, "a lit colour is not the specular term's");
    if (k->skips >= 0 && g_ge_specular_skips - skips_before != (unsigned long)k->skips) {
        fprintf(stderr, "specular_skip[%s]: %lu specular terms skipped, want %d\n", k->name,
                g_ge_specular_skips - skips_before, k->skips);
        expect(0, scenario, "a black specular term's power was computed");
    }
}

static void test_ge_specular_skip(void) {
    const float t = ldexpf(1.0f + ldexpf(1.0f, -10), -72);
    const SpecCase cases[] = {
        { "red-material", 0u, 0x000000u, 0x0000FFu, 0xFFFFFFu, 0xFFFFFFFFu,
          { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f, 255, 0, 0, -1, 0, 0u },
        { "green-material", 0u, 0x000000u, 0x00FF00u, 0xFFFFFFu, 0xFFFFFFFFu,
          { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f, 0, 255, 0, -1, 0, 0u },
        { "blue-material", 0u, 0x000000u, 0xFF0000u, 0xFFFFFFu, 0xFFFFFFFFu,
          { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f, 0, 0, 255, -1, 0, 0u },
        { "vertex-colour", 4u, 0x000000u, 0x000000u, 0xFFFFFFu, 0xFFFFFFFFu,
          { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f, 255, 255, 255, -1, 0, 0u },
        { "black-material", 0u, 0x000080u, 0x000000u, 0xFFFFFFu, 0xFFFFFFFFu,
          { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f, 128, 0, 0, -1, 0, 0u },
        { "mixed-lights", 0u, 0x000000u, 0xFFFFFFu, 0x000000u, 0xFFFFFFFFu,
          { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, 1.0f, 255, 255, 255, 3, 1, 0xFFFFFFu },
        { "infinite-power", 0u, 0x000000u, 0xFFFFFFu, 0xFFFFFFu, 0xFFFFFFFFu,
          { t, 0.0f, t }, { 1.0f, 0.0f, 0.0f }, ldexpf(1.0f, 100), 255, 255, 255, -1, 0, 0u },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) spec_run(&cases[i]);
}

/* ---- Lighting against PSP recordings ----
 *
 * One lit triangle per cell through the production T&L, read at the backend stand-in. light_draw
 * writes the common state, then the cell's own command words, then a triangle whose vertices share
 * one normal and, when `color` is given, one 8888 colour. */
#define LIST_LIGHT  0x08150000u
#define LIGHT_VERTS 0x08158000u
#define LIGHT_WORDS 24
#define LIST_HIGHLIGHT  0x08160000u
#define HIGHLIGHT_VERTS 0x08168000u
#define HIGHLIGHT_TEX   0x08170000u

static int light_draw(const char *scenario, const uint32_t *words, int n, const float normal[3],
                      const uint32_t *color) {
    s_pc = LIST_LIGHT;
    emit_setup();
    W(0x1D, 0);                                        /* no culling */
    W(0x50, 1);                                        /* gouraud */
    W(0x17, 1);                                        /* LIGHTINGENABLE */
    W(0x18, 0); W(0x19, 0); W(0x1A, 0); W(0x1B, 0);
    W(0x53, 0);                                        /* MATERIALUPDATE */
    for (uint32_t cmd = 0x54; cmd <= 0x57; cmd++) W(cmd, 0);
    W(0x58, 0xFF); W(0x5B, f24(1.0f));
    W(0xC0, 0);                                        /* texture map mode 0 */
    W(0x5C, 0); W(0x5D, 0xFF); W(0x5E, 0);
    W(0x5F, 0);                                        /* light 0 directional along +z */
    W(0x63, f24(0.0f)); W(0x64, f24(0.0f)); W(0x65, f24(1.0f));
    W(0x7B, f24(1.0f)); W(0x7C, 0); W(0x7D, 0);
    W(0x8F, 0); W(0x90, 0); W(0x91, 0);
    W(0x1E, 0);
    for (int i = 0; i < n; i++)
        if (words[i]) W(words[i] >> 24, words[i] & 0xFFFFFFu);
    W(0x12, color ? VT_TRANSFORM : VT_TRANSFORM & ~(7u << 2));
    static const float pos[3][2] = { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 0.0f, 1.0f } };
    uint32_t at = LIGHT_VERTS;
    for (int i = 0; i < 3; i++) {
        const float p[3] = { pos[i][0], pos[i][1], FRONT };
        if (color) { memcpy(SR_HOST(at), color, 4); at += 4u; }
        memcpy(SR_HOST(at), normal, 12); at += 12u;
        memcpy(SR_HOST(at), p, 12); at += 12u;
    }
    prim(3, 3, LIGHT_VERTS);
    W(0x17, 0);
    W(0x0F, 0);                                        /* FINISH */
    W(0x0C, 0);                                        /* END */

    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = spec_tri;
    hooks.flush = hook_flush;
    hooks.vram_dirty = hook_vram_dirty;
    s_spec_tris = 0;
    ge_set_gpu_hooks(&hooks);
    expect(ge_run_list(LIST_LIGHT, 0) == 0, scenario, "list did not reach END");
    ge_set_gpu_hooks(NULL);
    s_scenarios++;
    if (s_spec_tris == 1u) return 1;
    expect(0, scenario, "the triangle did not reach the backend once");
    return 0;
}

/* The material's ambient and diffuse colours are two registers, in whichever order they are set, and
 * MATERIALUPDATE does nothing for a vertex without a colour. MEASURED on a PSP-3000 (#5669, the
 * probe's ma-* cells; colours below are GE words, 0xBBGGRR). */
static void test_ge_material_colours(void) {
    static const float front[3] = { 0.0f, 0.0f, 1.0f };
    static const uint32_t vertex = 0xFF4080C0u;
    static const struct { const char *name; uint32_t w[LIGHT_WORDS]; int color; int r, g, b; } cells[] = {
        { "ambient-diffuse-lit", { 0x5CFFFFFFu, 0x550000FFu, 0x5600FF00u }, 0, 0xFF, 0, 0 },
        { "diffuse-ambient-lit", { 0x5CFFFFFFu, 0x5600FF00u, 0x550000FFu }, 0, 0xFF, 0, 0 },
        { "ambient-diffuse-unlit", { 0x17000000u, 0x550000FFu, 0x5600FF00u }, 0, 0xFF, 0, 0 },
        { "diffuse-ambient-unlit", { 0x17000000u, 0x5600FF00u, 0x550000FFu }, 0, 0xFF, 0, 0 },
        { "update-without-colour", { 0x53000007u, 0x5C404040u, 0x550000FFu, 0x5600FF00u, 0x18000001u,
                                     0x90FFFFFFu }, 0, 0x40, 0xFF, 0 },
        { "update-with-colour", { 0x53000007u, 0x5C404040u, 0x550000FFu, 0x5600FF00u, 0x18000001u,
                                  0x90FFFFFFu }, 1, 0xF0, 0xA0, 0x50 },
    };
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        char scenario[64];
        snprintf(scenario, sizeof scenario, "material[%s]", cells[i].name);
        if (!light_draw(scenario, cells[i].w, LIGHT_WORDS, front, cells[i].color ? &vertex : NULL)) continue;
        const GeVtx *v = &s_spec_vtx[0];
        if (v->r != cells[i].r || v->g != cells[i].g || v->b != cells[i].b) {
            fprintf(stderr, "%s: %02x%02x%02x, a PSP gives %02x%02x%02x\n", scenario, (unsigned)v->r,
                    (unsigned)v->g, (unsigned)v->b, (unsigned)cells[i].r, (unsigned)cells[i].g, (unsigned)cells[i].b);
            expect(0, scenario, "the colour is not the PSP's");
        }
    }
}

/* A camera turned by `deg` about y, as the recordings below turn it. Only the view matrix: the
 * stand-in reads lit vertices, so where they land does not matter. */
static int light_words_view(uint32_t *w, int deg) {
    const float a = (float)deg * (3.14159265f / 180.0f), c = cosf(a), s = sinf(a);
    const float view[12] = { c, 0, -s, 0, 1, 0, s, 0, c, 0, 0, 0 };
    int n = 0;
    w[n++] = 0x3C000000u;
    for (int i = 0; i < 12; i++) w[n++] = (0x3Du << 24) | f24(view[i]);
    return n;
}

/* Highlights and powered diffuse light as a PSP computes them (#5687): every cell of the public
 * recording pspautotests gpu/lighting/specular (tests at revision 49ed32cd, normals (nx, 0, nz)),
 * which prints each value as a step of four. */
static void test_ge_specular_recording(void) {
    static const struct { float e; int comp, slanted, view_deg; float nx, nz; int lo; } cells[] = {
        { 1.0f, 1, 0, 0, 0.31936815f, 0.9476307f, 240 },
        { 1.0f, 1, 0, 0, 0.49396285f, 0.86948299f, 220 },
        { 1.0f, 1, 0, 0, 0.64987391f, 0.76004201f, 192 },
        { 2.0f, 1, 0, 0, 0.31118634f, 0.95034891f, 228 },
        { 2.0f, 1, 0, 0, 0.48907378f, 0.87224239f, 188 },
        { 2.0f, 1, 0, 0, 0.64666802f, 0.76277161f, 132 },
        { 4.0f, 1, 0, 0, 0.29552022f, 0.95533651f, 208 },
        { 4.0f, 1, 0, 0, 0.47960147f, 0.87748641f, 128 },
        { 4.0f, 1, 0, 0, 0.64666802f, 0.76277161f, 68 },
        { 8.0f, 1, 0, 0, 0.29858342f, 0.95438355f, 160 },
        { 8.0f, 1, 0, 0, 0.47960147f, 0.87748641f, 64 },
        { 8.0f, 1, 0, 0, 0.64987391f, 0.76004201f, 16 },
        { 16.0f, 1, 0, 0, 0.29858342f, 0.95438355f, 96 },
        { 16.0f, 1, 0, 0, 0.49396285f, 0.86948299f, 12 },
        { 16.0f, 1, 0, 0, 0.64421767f, 0.76484221f, 0 },
        { 5.1f, 1, 0, 0, 0.29628628f, 0.95509917f, 196 },
        { 5.1f, 1, 0, 0, 0.47942555f, 0.87758255f, 112 },
        { 5.1f, 1, 0, 0, 0.65215683f, 0.75808406f, 48 },
        { 0.3f, 1, 0, 0, 0.3703618f, 0.92888761f, 248 },
        { 0.3f, 1, 0, 0, 0.48188704f, 0.87623334f, 244 },
        { 0.3f, 1, 0, 0, 0.64421767f, 0.76484221f, 236 },
        { 4.0f, 1, 1, 0, -0.29552022f, 0.95533651f, 72 },
        { 4.0f, 1, 1, 0, 0.10322432f, 0.99465811f, 212 },
        { 4.0f, 1, 1, 0, 0.47942555f, 0.87758255f, 248 },
        { 4.0f, 1, 1, 0, 0.84492022f, 0.53489232f, 96 },
        { 4.0f, 1, 1, 0, -0.80000001f, 0.60000002f, 0 },
        { 4.0f, 1, 0, 30, -0.56464249f, 0.82533562f, 196 },
        { 4.0f, 1, 0, 30, 0.0094234198f, 0.99995559f, 216 },
        { 4.0f, 1, 0, 30, 0.3050825f, 0.95232594f, 108 },
        { 4.0f, 2, 1, 0, 0.2080922f, 0.97810924f, 108 },
        { 4.0f, 2, 1, 0, 0.47942555f, 0.87758255f, 212 },
        { 4.0f, 2, 1, 0, 0.89120734f, 0.45359612f, 204 },
    };
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        const float l = cells[i].slanted ? 0.70710677f : 0.0f;
        const float normal[3] = { cells[i].nx, 0.0f, cells[i].nz };
        uint32_t w[32];
        int n = light_words_view(w, cells[i].view_deg);
        w[n++] = 0x56FFFFFFu; w[n++] = 0x57FFFFFFu;
        w[n++] = (0x5Bu << 24) | f24(cells[i].e);
        w[n++] = 0x18000001u;
        w[n++] = 0x5F000000u | (uint32_t)cells[i].comp;
        w[n++] = (0x63u << 24) | f24(l);
        w[n++] = (0x65u << 24) | f24(cells[i].slanted ? l : 1.0f);
        w[n++] = cells[i].comp == 2 ? 0x90FFFFFFu : 0x91FFFFFFu;
        char scenario[64];
        snprintf(scenario, sizeof scenario, "specular_recording[%u]", (unsigned)i);
        if (!light_draw(scenario, w, n, normal, NULL)) continue;
        const GeVtx *v = &s_spec_vtx[0];
        if (v->r < cells[i].lo || v->r > cells[i].lo + 3 || v->g != v->r || v->b != v->r) {
            fprintf(stderr, "%s: e=%g view=%d N=(%.3f, 0, %.3f): %d, a PSP gives %d to %d\n", scenario,
                    (double)cells[i].e, cells[i].view_deg, (double)normal[0], (double)normal[2], v->r, cells[i].lo,
                    cells[i].lo + 3);
            expect(0, scenario, "the highlight is not the PSP's");
        }
    }
    /* The power itself where the recording does not reach. */
    expect(ge_light_pow_for_test(0.0f, 0.0f) == 1.0f && ge_light_pow_for_test(-1.0f, 0.0f) == 1.0f &&
               ge_light_pow_for_test(0.0f, 2.0f) == 0.0f && ge_light_pow_for_test(0.5f, -1.0f) == 1.0f &&
               ge_light_pow_for_test(0.5f, 0x1p64f) == 0.0f && ge_light_pow_for_test(1.0f, 0x1p64f) == 1.0f &&
               ge_light_pow_for_test(0.75f, 2.0f) == 0.5f,
           "specular_recording", "the power's edges are not the PSP's");
    /* The exponent's cut to 4 mantissa bits, which the recording's source states and none of its
     * values shows: 17.9 acts as 17, so N.H = 0.96 gives 105 where an uncut 17.9 gives 100. */
    const float normal[3] = { 0.28f, 0.0f, 0.96f };
    const uint32_t w[] = { 0x57FFFFFFu, (0x5Bu << 24) | f24(17.9f), 0x18000001u, 0x5F000001u, 0x91FFFFFFu };
    if (light_draw("specular_exponent_cut", w, (int)(sizeof w / sizeof w[0]), normal, NULL))
        expect(s_spec_vtx[0].r == 105, "specular_exponent_cut", "the exponent keeps more than 4 mantissa bits");
}

/* Texture map mode 2 as a PSP computes it (#5687): every cell of the public recording pspautotests
 * gpu/lighting/shademap (same revision, normals (nx, 0.6, nz)). S comes from a light along
 * (size, 0, size) and T from one along (0, 0, size); the recorded values are texels of 256. */
static void test_ge_shade_map_recording(void) {
    static const struct { int comp, size, lighting, lights, view_deg; float nx, nz; int s, t; } cells[] = {
        { 0, 1, 1, 1, 0, -0.57388484f, 0.55736536f, 126, 199 },
        { 0, 1, 1, 1, 0, -0.22385438f, 0.76804245f, 177, 226 },
        { 0, 1, 1, 1, 0, 0.15893546f, 0.78405327f, 213, 228 },
        { 0, 1, 1, 1, 0, 0.53834993f, 0.59175956f, 230, 203 },
        { 1, 1, 1, 1, 0, -0.57122761f, 0.5600884f, 166, 199 },
        { 1, 1, 1, 1, 0, -0.22539194f, 0.76759267f, 207, 226 },
        { 1, 1, 1, 1, 0, 0.15893546f, 0.78405327f, 228, 228 },
        { 1, 1, 1, 1, 0, 0.51537412f, 0.61187375f, 225, 206 },
        { 2, 1, 1, 1, 0, -0.57388484f, 0.55736536f, 126, 199 },
        { 2, 1, 1, 1, 0, -0.22385438f, 0.76804245f, 177, 226 },
        { 2, 1, 1, 1, 0, 0.15893546f, 0.78405327f, 213, 228 },
        { 2, 1, 1, 1, 0, 0.53834993f, 0.59175956f, 230, 203 },
        { 1, 1, 0, 1, 0, -0.57122761f, 0.5600884f, 166, 199 },
        { 1, 1, 0, 1, 0, -0.22539194f, 0.76759267f, 207, 226 },
        { 1, 1, 0, 1, 0, 0.15893546f, 0.78405327f, 228, 228 },
        { 1, 1, 0, 1, 0, 0.51537412f, 0.61187375f, 225, 206 },
        { 1, 1, 1, 0, 0, -0.57122761f, 0.5600884f, 166, 199 },
        { 1, 1, 1, 0, 0, -0.22539194f, 0.76759267f, 207, 226 },
        { 1, 1, 1, 0, 0, 0.15893546f, 0.78405327f, 228, 228 },
        { 1, 1, 1, 0, 0, 0.51537412f, 0.61187375f, 225, 206 },
        { 1, 0, 1, 1, 0, -0.57388484f, 0.55736536f, 199, 199 },
        { 1, 0, 1, 1, 0, -0.22539194f, 0.76759267f, 226, 226 },
        { 1, 0, 1, 1, 0, 0.15893546f, 0.78405327f, 228, 228 },
        { 1, 0, 1, 1, 0, 0.51537412f, 0.61187375f, 206, 206 },
        { 1, 3, 1, 1, 0, -0.57122761f, 0.5600884f, 166, 199 },
        { 1, 3, 1, 1, 0, -0.22539194f, 0.76759267f, 207, 226 },
        { 1, 3, 1, 1, 0, 0.15893546f, 0.78405327f, 228, 228 },
        { 1, 3, 1, 1, 0, 0.51537412f, 0.61187375f, 225, 206 },
        { 1, 1, 1, 1, 30, -0.57038575f, 0.56094569f, 189, 216 },
        { 1, 1, 1, 1, 30, -0.23258708f, 0.76544315f, 221, 230 },
        { 1, 1, 1, 1, 30, 0.19302012f, 0.7763654f, 229, 217 },
        { 1, 1, 1, 1, 30, 0.51537412f, 0.61187375f, 214, 186 },
    };
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        const float normal[3] = { cells[i].nx, 0.6f, cells[i].nz };
        const float len = cells[i].size == 1 ? 0.70710677f : (float)cells[i].size;
        uint32_t w[48];
        int n = light_words_view(w, cells[i].view_deg);
        w[n++] = 0x17000000u | (uint32_t)cells[i].lighting;
        for (uint32_t l = 0; l < 2u; l++) {
            w[n++] = ((0x18u + l) << 24) | (uint32_t)cells[i].lights;
            w[n++] = ((0x5Fu + l) << 24) | (uint32_t)cells[i].comp;
            w[n++] = ((0x63u + 3u * l) << 24) | f24(l ? len : 0.0f);
            w[n++] = ((0x64u + 3u * l) << 24);
            w[n++] = ((0x65u + 3u * l) << 24) | f24(l ? len : (float)cells[i].size);
        }
        w[n++] = 0xC0000002u;                         /* texture map mode 2 */
        w[n++] = 0xC1000001u;                         /* S from light 1, T from light 0 */
        w[n++] = 0xB8000808u;                         /* 256 x 256 */
        char scenario[64];
        snprintf(scenario, sizeof scenario, "shade_map_recording[%u]", (unsigned)i);
        if (!light_draw(scenario, w, n, normal, NULL)) continue;
        const int s = (int)floorf(s_spec_vtx[0].u / s_spec_vtx[0].rw), t = (int)floorf(s_spec_vtx[0].v / s_spec_vtx[0].rw);
        if (s != cells[i].s || t != cells[i].t) {
            fprintf(stderr, "%s: S %d T %d, a PSP gives S %d T %d\n", scenario, s, t, cells[i].s, cells[i].t);
            expect(0, scenario, "the texel is not the PSP's");
        }
    }
}

/* One light of each type and component set as a PSP lights with it (#5671): the public recording
 * pspautotests gpu/commands/light (same revision). Left out are "Attenuation large" and "Spot 1.0
 * cutoff=1.0", whose values hang on where inside a two-pixel quad the PSP samples. `add` is the light's position from the vertex (its direction for a
 * directional light); the spot and exponent registers are raw words, so that NaN and infinity are
 * the recording's. Every cell runs on each of the four lights in turn; the other three stay off, with
 * a direction, exponent and cutoff that would leave a spot light dark. Colours are GE words, 0xBBGGRR: ambient blue, diffuse green, specular red. A
 * value may be one unit off: the PSP rounds its products in a way the recording does not explain. */
static void test_ge_light_recording(void) {
    enum { NONE = -1 };
    static const struct {
        const char *name; float add[3], att[3]; uint32_t dir[3], spot_exp, spot_cut, coef; int nz;
        int want[9];        /* directional, point, spot: each diffuse, + specular, powered diffuse */
    } cells[] = {
        { "Diffuse 1.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFFFF00, 0xFFFFFF, 0xFFFF00, 0xFFFF00, 0xFFFFFF, 0xFFFF00, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Diffuse 0.0", { 0.5f, 0.5f, 0 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFF0000, 0xFF00B5, 0xFF0000, 0xFF0000, 0xFF00B5, 0xFF0000, 0x000000, 0x000000, 0x000000 } },
        { "Diffuse 0.5", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFF8000, 0xFF80DD, 0xFF8000, 0xFF7F00, 0xFF7FDD, 0xFF7F00, 0x7F3F00, 0x7F3F6E, 0x7F3F00 } },
        { "Diffuse -0.5", { 1, 1, -0.817f }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFF0000, 0xFF0000, 0xFF0000, 0xFF0000, 0xFF0000, 0xFF0000, 0x000000, 0x000000, 0x000000 } },
        { "Attenuation 0.5", { 0, 0, 2 }, { 0, 1, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFFFF00, 0xFFFFFF, 0xFFFF00, 0x808000, 0x808080, 0x808000, 0x808000, 0x808080, 0x808000 } },
        { "Attenuation pow(0.5)", { 0, 0, 2 }, { 0, 0, 1 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFFFF00, 0xFFFFFF, 0xFFFF00, 0x3F3F00, 0x3F3F3F, 0x3F3F00, 0x3F3F00, 0x3F3F3F, 0x3F3F00 } },
        { "Attenuation tiny", { 0, 0, 1000 }, { 0, 1, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFFFF00, 0xFFFFFF, 0xFFFF00, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000 } },
        { "Attenuation -1.0", { 0, 0, 1 }, { -1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { 0xFFFF00, 0xFFFFFF, 0xFFFF00, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000, 0x000000 } },
        { "Spot z=1", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x949400, 0x949494, 0x949400 } },
        { "Spot z=-1", { 0, 0, -1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot xyz=1", { 1, 1, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFF9300, 0xFF93E3, 0xFF9300 } },
        { "Spot z=0", { 1, 0, 0 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot zero vector", { 1, 1, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x000000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot NAN", { 1, 1, 1 }, { 1, 0, 0 }, { 0x7FC000u, 0x7FC000u, 0x7FC000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFF9300, 0xFF93E3, 0xFF9300 } },
        { "Spot -NAN", { 1, 1, 1 }, { 1, 0, 0 }, { 0xFFC000u, 0xFFC000u, 0xFFC000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot INFINITY", { 1, 1, 1 }, { 1, 0, 0 }, { 0x7F8000u, 0x7F8000u, 0x7F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFF9300, 0xFF93E3, 0xFF9300 } },
        { "Spot -INFINITY", { 1, 1, 1 }, { 1, 0, 0 }, { 0xFF8000u, 0xFF8000u, 0xFF8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot e=2", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x400000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x545400, 0x545454, 0x545400 } },
        { "Spot e=0.5", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x3F0000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xCACA00, 0xCACACA, 0xCACA00 } },
        { "Spot e=0.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot zero vector e=0.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x000000u },
          0x000000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot e=NAN", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x7FC000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot e=-NAN", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0xFFC000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot e=INF", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x7F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot e=-INF", { 0, 0, 1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0xFF8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot negative cutoff + e=0.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0xBF8000u },
          0x000000u, 0xC2C800u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot negative cutoff + e=2.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0xBF8000u },
          0x400000u, 0xC2C800u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot 1.0 cutoff=2.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x000000u, 0x400000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot 1.0 cutoff=-NAN", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x000000u, 0xFFC000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot 1.0 cutoff=-INF", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x000000u, 0xFF8000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0xFFFF00, 0xFFFFFF, 0xFFFF00 } },
        { "Spot 1.0 cutoff=NAN", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x000000u, 0x7FC000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Spot 1.0 cutoff=INF", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x000000u, 0x7F8000u, 0x3F8000u, 1, { NONE, NONE, NONE, NONE, NONE, NONE, 0x000000, 0x000000, 0x000000 } },
        { "Diffuse 1.0 pow e=1.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F8000u, 1, { NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00 } },
        { "Diffuse 1.0 pow e=0.0", { 0, 0, 1 }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x000000u, 1, { NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00 } },
        { "Diffuse -1.0 pow e=0.0", { 0, 0, -1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x000000u, 1, { NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00 } },
        { "Diffuse -1.0 pow e=2.0", { 0, 0, -1 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x400000u, 1, { NONE, NONE, 0xFF0000, NONE, NONE, 0xFF0000, NONE, NONE, 0xFF0000 } },
        { "Diffuse 0.5 pow e=2.0", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x400000u, 1, { NONE, NONE, 0xFF4000, NONE, NONE, 0xFF3F00, NONE, NONE, 0x7F1F00 } },
        { "Diffuse 0.5 pow e=0.5", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0x3F0000u, 1, { NONE, NONE, 0xFFC000, NONE, NONE, 0xFFBF00, NONE, NONE, 0x7F5F00 } },
        { "Diffuse 0.5 pow e=-1.0", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x000000u, 0x000000u, 0x3F8000u },
          0x3F8000u, 0x000000u, 0xBF8000u, 1, { NONE, NONE, 0xFFFF00, NONE, NONE, 0xFFFF00, NONE, NONE, 0x7F7F00 } },
        { "Diffuse 0.0 spec e=0.0", { 0.5f, 0.5f, 0 }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x000000u, 1, { NONE, 0xFF00FF, NONE, NONE, 0xFF00FF, NONE, NONE, 0xFF00FF, NONE } },
        { "Diffuse -0.5 spec e=0.0", { 1, 1, -0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x000000u, 1, { NONE, 0xFF0000, NONE, NONE, 0xFF0000, NONE, NONE, 0xFF0000, NONE } },
        { "Diffuse 0.5 spec e=0.5", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x3F0000u, 1, { NONE, 0xFF80EE, NONE, NONE, 0xFF7FEE, NONE, NONE, 0xFF7FEE, NONE } },
        { "Diffuse 0.5 spec e=2.0", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x400000u, 1, { NONE, 0xFF80BB, NONE, NONE, 0xFF7FBB, NONE, NONE, 0xFF7FBB, NONE } },
        { "Diffuse 0.5 spec e=-2.0", { 1, 1, 0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0xC00000u, 1, { NONE, 0xFF80FF, NONE, NONE, 0xFF7FFF, NONE, NONE, 0xFF7FFF, NONE } },
        { "Diffuse 0.5 spec=-0.5 e=0.0", { 1, 1, -0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x000000u, -1, { NONE, 0xFF80FF, NONE, NONE, 0xFF7FFF, NONE, NONE, 0xFF7FFF, NONE } },
        { "Diffuse 0.5 spec=-0.5 e=1.0", { 1, 1, -0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x3F8000u, -1, { NONE, 0xFF8000, NONE, NONE, 0xFF7F00, NONE, NONE, 0xFF7F00, NONE } },
        { "Diffuse 0.5 spec=-0.5 e=2.0", { 1, 1, -0.817f }, { 1, 0, 0 }, { 0x3F8000u, 0x3F8000u, 0x3F8000u },
          0x000000u, 0xC2C800u, 0x400000u, -1, { NONE, 0xFF8000, NONE, NONE, 0xFF7F00, NONE, NONE, 0xFF7F00, NONE } },
    };
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        for (uint32_t run = 0; run < 36u; run++) {
            const uint32_t k = run % 9u, light = run / 9u;
            if (cells[i].want[k] == NONE) continue;
            const uint32_t type = k / 3u, comp = k % 3u;
            const float at[3] = { -1.0f, -1.0f, FRONT };      /* light_draw's first vertex */
            const float normal[3] = { 0.0f, 0.0f, (float)cells[i].nz };
            uint32_t w[48];
            int n = 0;
            w[n++] = 0x55FFFFFFu; w[n++] = 0x56FFFFFFu; w[n++] = 0x57FFFFFFu;
            w[n++] = 0x5B000000u | cells[i].coef;
            for (uint32_t other = 0; other < 4u; other++) {
                if (other == light) continue;
                for (uint32_t c = 0; c < 3u; c++) w[n++] = ((0x6Fu + 3u * other + c) << 24) | f24(-1.0f);
                w[n++] = ((0x87u + other) << 24) | f24(64.0f);
                w[n++] = ((0x8Bu + other) << 24) | f24(2.0f);
            }
            w[n++] = ((0x18u + light) << 24) | 1u;
            w[n++] = ((0x5Fu + light) << 24) | (type << 8) | comp;
            for (uint32_t c = 0; c < 3u; c++) {
                w[n++] = ((0x63u + 3u * light + c) << 24) | f24(cells[i].add[c] + (type ? at[c] : 0.0f));
                w[n++] = ((0x6Fu + 3u * light + c) << 24) | cells[i].dir[c];
                w[n++] = ((0x7Bu + 3u * light + c) << 24) | f24(cells[i].att[c]);
            }
            w[n++] = ((0x87u + light) << 24) | cells[i].spot_exp;
            w[n++] = ((0x8Bu + light) << 24) | cells[i].spot_cut;
            w[n++] = ((0x8Fu + 3u * light) << 24) | 0xFF0000u;
            w[n++] = ((0x90u + 3u * light) << 24) | 0x00FF00u;
            w[n++] = ((0x91u + 3u * light) << 24) | 0x0000FFu;
            char scenario[96];
            snprintf(scenario, sizeof scenario, "light_recording[light%u/%s/%u]", (unsigned)light, cells[i].name,
                     (unsigned)k);
            if (!light_draw(scenario, w, n, normal, NULL)) continue;
            const GeVtx *v = &s_spec_vtx[0];
            const int want = cells[i].want[k];
            if (abs(v->r - (want & 0xFF)) > 1 || abs(v->g - ((want >> 8) & 0xFF)) > 1 ||
                abs(v->b - (want >> 16)) > 1) {
                fprintf(stderr, "%s: %02x%02x%02x, a PSP gives %06x\n", scenario, (unsigned)v->b, (unsigned)v->g,
                        (unsigned)v->r, (unsigned)want);
                expect(0, scenario, "the light is not the PSP's");
            }
        }
    }
}

/* LIGHTMODE 1 keeps the highlight out of a textured draw's vertex colour and hands it over apart; an
 * untextured draw lights as with LIGHTMODE 0. MEASURED on a PSP-3000 (#5671): grey light 404040 and a
 * full highlight of 606060. The pixels are gpu-coherence-selftest's lighting case. */
static void test_ge_separate_highlight(void) {
    static const float front[3] = { 0.0f, 0.0f, 1.0f };
    static const struct { uint32_t mode, tex; int rgb; uint32_t highlight; } cells[] = {
        { 0u, 1u, 0xA0, 0u }, { 1u, 1u, 0x40, 0x606060u }, { 0u, 0u, 0xA0, 0u }, { 1u, 0u, 0xA0, 0u },
    };
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        const uint32_t w[] = { 0x5E000000u | cells[i].mode, 0x1E000000u | cells[i].tex, 0x56FFFFFFu, 0x57FFFFFFu,
                               0x18000001u, 0x5F000001u, 0x90404040u, 0x91606060u };
        char scenario[64];
        snprintf(scenario, sizeof scenario, "separate_highlight[mode%u-tex%u]", (unsigned)cells[i].mode,
                 (unsigned)cells[i].tex);
        if (!light_draw(scenario, w, (int)(sizeof w / sizeof w[0]), front, NULL)) continue;
        const GeVtx *v = &s_spec_vtx[0];
        expect(v->r == cells[i].rgb && v->g == v->r && v->b == v->r && v->highlight == cells[i].highlight,
               scenario, "the vertex colour and the highlight are not the PSP's");
    }
}

/* A separate highlight that differs from vertex to vertex, drawn by the software renderer as each
 * primitive that carries one. The vertex colour is the specular material (MATERIALUPDATE bit 2)
 * under a full highlight, and every other term is black, so with LIGHTMODE 1 and a texture the
 * picture is the highlight alone, and with LIGHTMODE 0 and no texture it is the same colours as
 * vertex colours. The two must be one picture: the highlight is interpolated, clipped and picked
 * per primitive as a vertex colour is. The Vulkan half is gpu-coherence-selftest's lighting case. */
static void test_ge_highlight_shapes(void) {
    static const struct { const char *name; uint32_t type; int flat; int n; float p[3][3]; int px, colours; } shapes[] = {
        { "triangle", 3, 0, 3, { { -1, -1, FRONT }, { 1, -1, FRONT }, { 0, 1, FRONT } }, 1000, 100 },
        { "flat-triangle", 3, 1, 3, { { -1, -1, FRONT }, { 1, -1, FRONT }, { 0, 1, FRONT } }, 1000, 1 },
        { "near-crossing", 3, 0, 3, { { -1, -1, FRONT }, { 1, -1, FRONT }, { 0, 1, BEHIND } }, 1000, 100 },
        { "line", 1, 0, 2, { { -1, -1, FRONT }, { 1, 0.5f, FRONT } }, 60, 60 },
        { "sprite", 6, 0, 2, { { -1, 1, FRONT }, { 1, -1, FRONT } }, 1000, 1 },
        { "point", 0, 0, 1, { { 0, 0, FRONT } }, 1, 1 },
    };
    static const uint32_t colour[3] = { 0xFF0020F0u, 0xFF40C010u, 0xFFE06080u };
    static uint32_t picture[2][512u * 272u];
    for (size_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        char scenario[64];
        snprintf(scenario, sizeof scenario, "highlight_shape[%s]", shapes[i].name);
        for (uint32_t separate = 0; separate < 2u; separate++) {
            s_pc = LIST_HIGHLIGHT;
            emit_setup();
            W(0xD6, 0); W(0xD7, 0xFFFF);
            W(0x1D, 0);
            W(0x50, shapes[i].flat ? 0u : 1u);
            W(0x17, 1);
            W(0x18, 1); W(0x19, 0); W(0x1A, 0); W(0x1B, 0);
            W(0x53, 4);                                /* specular material from the vertex */
            for (uint32_t cmd = 0x54; cmd <= 0x57; cmd++) W(cmd, 0);
            W(0x58, 0xFF); W(0x5B, f24(1.0f));
            W(0x5C, 0); W(0x5D, 0xFF); W(0x5E, separate);
            W(0x5F, 1);                                /* directional along +z, with a highlight */
            W(0x63, 0); W(0x64, 0); W(0x65, f24(1.0f));
            W(0x8F, 0); W(0x90, 0); W(0x91, 0xFFFFFFu);
            W(0xC0, 0);
            W(0x1E, separate);
            W(0xA0, HIGHLIGHT_TEX & 0x00FFFFFFu);
            W(0xA8, 8u | ((HIGHLIGHT_TEX & 0xFF000000u) >> 8));
            W(0xB8, (3u << 8) | 3u);
            W(0xC2, 0); W(0xC3, 3); W(0xC6, 0); W(0xC7, 0); W(0xC9, 0); W(0xCB, 0);
            memset(SR_HOST(HIGHLIGHT_TEX), 0xFF, 64u * 4u);
            W(0x12, VT_TRANSFORM);
            const float normal[3] = { 0.0f, 0.0f, 1.0f };
            for (int v = 0; v < shapes[i].n; v++) {
                const uint32_t at = HIGHLIGHT_VERTS + (uint32_t)v * VSTRIDE;
                memcpy(SR_HOST(at), &colour[v], 4);
                memcpy(SR_HOST(at + 4u), normal, 12);
                memcpy(SR_HOST(at + 16u), shapes[i].p[v], 12);
            }
            prim(shapes[i].type, (uint32_t)shapes[i].n, HIGHLIGHT_VERTS);
            W(0x17, 0); W(0x1E, 0); W(0x5E, 0); W(0x53, 0); W(0x50, 1);
            W(0x0F, 0);                                /* FINISH */
            W(0x0C, 0);                                /* END */
            memset(SR_HOST(0x04044000u), 0, sizeof picture[0]);
            ge_set_gpu_hooks(NULL);
            expect(ge_run_list(LIST_HIGHLIGHT, 0) == 0, scenario, "list did not reach END");
            memcpy(picture[separate], SR_HOST(0x04044000u), sizeof picture[0]);
            s_scenarios++;
        }
        int px = 0, colours = 0, off = 0;
        uint32_t last = 0u;
        for (size_t at = 0; at < sizeof picture[0] / sizeof picture[0][0]; at++) {
            const uint32_t want = picture[0][at] & 0xFFFFFFu, got = picture[1][at] & 0xFFFFFFu;
            if (want) { px++; if (want != last) { colours++; last = want; } }
            for (int sh = 0; sh < 24; sh += 8) {
                const int d = abs((int)((want >> sh) & 0xFFu) - (int)((got >> sh) & 0xFFu));
                if (d > off) off = d;
            }
        }
        if (px < shapes[i].px || colours < shapes[i].colours || off > 1) {
            fprintf(stderr, "%s: %d pixels, %d colour changes, %d off at most\n", scenario, px, colours, off);
            expect(0, scenario, off > 1 ? "the highlight is not drawn as the vertex colour is"
                                        : "the primitive drew too little to show its highlight");
        }
    }
}

/* Widescreen Fill (#1881), the software rasterizer's wing canvases. One list on a display
 * framebuffer: sceGuClear-style 64-pixel clear strips, a transform-mode quad from guest x -240
 * to 720 (rows 68..203), the band shapes below, and a through-mode bar over the screen's width
 * (rows 100..139); the fade variant ends with an untextured whole-screen sprite.
 *
 * The band shapes pin where the wings put geometry. Rows 4..63 hold shapes in or across the
 * left edge, rows 208..267 shapes in or across the right edge: flat triangle pairs, a gouraud
 * pair across the edge, and transform-mode sprites, one with a corner in (-1, 0). Every corner
 * lies at a non-integer multiple of 1/16 that the identity transform keeps exact. Each shape
 * is drawn a second time WIDE_K pixels toward the centre, wholly on screen, so the authentic
 * frame shows what the rasterizer gives that shape whole: left-wing canvas column c must hold
 * frame column c - D + WIDE_K, and right-wing column c frame column c - D + 480 - WIDE_K.
 * Moving a wing by a pixel, dropping one, or rounding a sprite corner differently fails that.
 *
 * At each window aspect, with Fill on, guest VRAM must be byte-identical to Fill off, the
 * wings must hold the quad, the shapes as mapped above and the clear colour elsewhere, the bar
 * must reach no wing pixel, the fade must cover them, a scissor narrower than the screen must
 * keep every draw out of them, a shown canvas must be cleared by its next wing draw, the GE
 * clock must not change, and the vertices a backend's wing hook receives must be the guest's,
 * snapped to the 28.4 grid and shifted by whole pixels. gpu-coherence-selftest runs the same
 * list on the Vulkan backend and compares the canvases. */
#define LIST_WIDE      0x08130000u
#define WIDE_VERTS     0x08134000u
#define WIDE_FB        0x04000000u
#define WIDE_VRAM      0x04000000u
#define WIDE_VRAM_SIZE 0x00200000u
#define WIDE_D         76
#define WIDE_K         270
#define WIDE_BG        0xff302010u
#define WIDE_QUAD      0xff20c040u
#define WIDE_BAR       0xff0000ffu
#define WIDE_FADE      0xff808080u
enum { WF_FADE = 1, WF_NARROW = 2, WF_NOCLEAR = 4, WF_CAPTURE = 8 };

typedef struct { float x0, x1, y0, y1; uint32_t c0, c1; int sprite, right; } WideShape;
static const WideShape k_wide_shapes[] = {
    { -50.625f,  -30.0f,     4.25f,  17.0f,   0xff4060a0u, 0xff4060a0u, 0, 0 },
    { -20.625f,   19.6875f, 21.25f,  34.0f,   0xff1080f0u, 0xfff08010u, 0, 0 },
    { -11.25f,    -0.9375f, 38.25f,  51.0f,   0xffa0a020u, 0xffa0a020u, 1, 0 },
    {  -0.9375f,  18.75f,   55.25f,  63.75f,  0xff20a0a0u, 0xff20a0a0u, 1, 0 },
    { 510.0f,    530.625f,  208.25f, 221.0f,  0xff6040a0u, 0xff6040a0u, 0, 1 },
    { 460.3125f, 500.625f,  225.25f, 238.0f,  0xfff08010u, 0xff1080f0u, 0, 1 },
    { 491.25f,   501.5625f, 242.25f, 255.0f,  0xff20a0a0u, 0xff20a0a0u, 1, 1 },
    { 460.3125f, 481.875f,  259.25f, 267.75f, 0xffa0a020u, 0xffa0a020u, 1, 1 },
};
#define WIDE_NSHAPES (sizeof k_wide_shapes / sizeof k_wide_shapes[0])

static uint32_t s_wide_vc;

static void wide_vtx(uint32_t color, float x, float y) {
    uint8_t *d = (uint8_t *)SR_HOST(s_wide_vc);
    const float pos[3] = { x, y, 0.0f };
    memcpy(d, &color, 4);
    memcpy(d + 4, pos, 12);
    s_wide_vc += 16u;
}

static void wide_matrix(uint32_t cmd, const float *m, int n) {
    W(cmd, 0u);
    for (int i = 0; i < n; i++) W(cmd + 1u, f24(m[i]));
}

/* One shape, moved `shift` guest pixels, in clip space under the identity transform. */
static void wide_shape(const WideShape *sh, float shift) {
    const float x0 = (sh->x0 + shift - 240.0f) / 240.0f, x1 = (sh->x1 + shift - 240.0f) / 240.0f;
    const float y0 = (136.0f - sh->y0) / 136.0f, y1 = (136.0f - sh->y1) / 136.0f;
    const uint32_t at = s_wide_vc;
    W(0x50, sh->c0 != sh->c1 ? 1u : 0u);   /* gouraud for the gradient pairs */
    if (sh->sprite) {
        wide_vtx(sh->c1, x0, y0); wide_vtx(sh->c1, x1, y1);
    } else {
        wide_vtx(sh->c0, x0, y0); wide_vtx(sh->c1, x1, y0); wide_vtx(sh->c0, x0, y1);
        wide_vtx(sh->c1, x1, y0); wide_vtx(sh->c1, x1, y1); wide_vtx(sh->c0, x0, y1);
    }
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, sh->sprite ? (6u << 16) | 2u : (3u << 16) | 6u);
}

static void build_wide_list(int flags) {
    const uint32_t through = (7u << 2) | (3u << 7) | (1u << 23), transform = (7u << 2) | (3u << 7);
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
    W(0x10, 0x080000u);                    /* BASE: vertices at 0x08xxxxxx */
    W(0x13, 0u);
    W(0x9C, WIDE_FB & 0x00FFFFFFu);
    W(0x9D, 512u);
    W(0xD2, 3u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 479u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | ((flags & WF_NARROW) ? 400u : 479u));
    W(0xD6, 0u);
    W(0xD7, 0xFFFFu);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0x50, 0u);                           /* flat shading */
    W(0xE8, 0u);
    W(0xE9, 0u);

    uint32_t at = s_wide_vc;
    if (!(flags & (WF_NOCLEAR | WF_CAPTURE))) {
        for (int i = 0; i < 8; i++) {
            wide_vtx(WIDE_BG, (float)(i * 64), 0.0f);
            wide_vtx(WIDE_BG, (float)(i * 64 + 64), 272.0f);
        }
        W(0xD3, 0x301u);                   /* clear colour and alpha */
        W(0x12, through);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (6u << 16) | 16u);
        W(0xD3, 0u);
    }

    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float ident44[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    wide_matrix(0x3A, ident43, 12);
    wide_matrix(0x3C, ident43, 12);
    wide_matrix(0x3E, ident44, 16);
    W(0x42, f24(240.0f));
    W(0x43, f24(-136.0f));
    W(0x44, f24(-32000.0f));
    W(0x45, f24(2048.0f));
    W(0x46, f24(2048.0f));
    W(0x47, f24(32767.5f));
    W(0x4C, (2048u - 240u) << 4);
    W(0x4D, (2048u - 136u) << 4);
    W(0x12, transform);
    if (flags & WF_CAPTURE) {
        /* Corners between sixteenths of a pixel (guest x about -50.3, 39.6, 520.4 and -10.3), with w 2.
         * The projection puts them on the 28.4 grid before the wing hook gets them (#5832, #6099). */
        float half[16];
        for (int i = 0; i < 16; i++) half[i] = 2.0f * ident44[i];
        half[10] = 1.0f;
        wide_matrix(0x3E, half, 16);
        at = s_wide_vc;
        wide_vtx(WIDE_QUAD, -1.2095833f, 0.5f); wide_vtx(WIDE_QUAD, -0.835f, 0.5f);
        wide_vtx(WIDE_QUAD, -1.2095833f, -0.5f);
        wide_vtx(WIDE_QUAD, 1.2016f, 0.5f); wide_vtx(WIDE_QUAD, 0.835f, 0.5f);
        wide_vtx(WIDE_QUAD, 1.2016f, -0.5f);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (3u << 16) | 6u);
        at = s_wide_vc;
        wide_vtx(WIDE_BAR, -1.0429f, 0.9f); wide_vtx(WIDE_BAR, -0.5f, 0.8f);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (6u << 16) | 2u);
        W(0x0F, 0u);
        W(0x0C, 0u);
        return;
    }
    if (!(flags & WF_NOCLEAR)) {
        at = s_wide_vc;                    /* clip x -2..2 is guest x -240..720 */
        wide_vtx(WIDE_QUAD, -2.0f, 0.5f); wide_vtx(WIDE_QUAD, 2.0f, 0.5f); wide_vtx(WIDE_QUAD, -2.0f, -0.5f);
        wide_vtx(WIDE_QUAD, 2.0f, 0.5f); wide_vtx(WIDE_QUAD, 2.0f, -0.5f); wide_vtx(WIDE_QUAD, -2.0f, -0.5f);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (3u << 16) | 6u);
    }
    for (size_t i = 0; i < WIDE_NSHAPES; i++) {
        wide_shape(&k_wide_shapes[i], 0.0f);
        wide_shape(&k_wide_shapes[i], k_wide_shapes[i].right ? -(float)WIDE_K : (float)WIDE_K);
    }
    W(0x50, 0u);

    at = s_wide_vc;
    wide_vtx(WIDE_BAR, 0.0f, 100.0f); wide_vtx(WIDE_BAR, 480.0f, 140.0f);
    if (flags & WF_FADE) { wide_vtx(WIDE_FADE, 0.0f, 0.0f); wide_vtx(WIDE_FADE, 480.0f, 272.0f); }
    W(0x12, through);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | ((flags & WF_FADE) ? 4u : 2u));
    W(0x0F, 0u);
    W(0x0C, 0u);
}

/* Run the list with wing width `wing` from zeroed VRAM and copy all of guest VRAM to `vram`. */
static void run_wide_list(int wing, int flags, uint8_t *vram) {
    memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
    expect(ge_wide_set_wing(wing) == wing, "wide_fill", "the wing width is taken as given");
    ge_wide_note_display(WIDE_FB);
    build_wide_list(flags);
    expect(ge_run_list(LIST_WIDE, 0) == 0, "wide_fill", "list did not reach END");
    memcpy(vram, SR_HOST(WIDE_VRAM), WIDE_VRAM_SIZE);
}

/* The colour canvas pixel (x, y) must hold, from the authentic frame `frame` of the same list. */
static uint32_t wide_want(const uint32_t *frame, int wing, int flags, uint32_t x, uint32_t y) {
    const uint32_t d = (uint32_t)wing;
    if (x >= 2u * d) return 0u;
    if (flags & WF_FADE) return WIDE_FADE;
    if (y >= 68u && y <= 203u) return (flags & WF_NOCLEAR) ? 0u : WIDE_QUAD;
    if (y < 68u && x < d) return frame[y * 512u + x - d + WIDE_K];
    if (y > 203u && x >= d) return frame[y * 512u + x - d + 480u - WIDE_K];
    return (flags & WF_NOCLEAR) ? 0u : WIDE_BG;
}

static size_t wide_check_canvas(const char *name, int wing, int flags, const uint32_t *frame) {
    int fmt = -1;
    const uint32_t *c = ge_wide_canvas(WIDE_FB, &fmt);
    if (!c || fmt != 3) { expect(0, "wide_fill", "Fill on draws the canvas"); return 1; }
    size_t bad = 0;
    for (uint32_t y = 0; y < 272u; y++)
        for (uint32_t x = 0; x < GE_WIDE_CANVAS_W; x++) {
            const uint32_t want = wide_want(frame, wing, flags, x, y);
            if (c[y * GE_WIDE_CANVAS_W + x] != want) {
                if (!bad)
                    fprintf(stderr, "wide_fill: %s canvas (%u,%u) = %08x, want %08x (flags=%d)\n",
                            name, x, y, (unsigned)c[y * GE_WIDE_CANVAS_W + x], (unsigned)want, flags);
                bad++;
            }
        }
    /* Spot checks the mapping cannot satisfy vacuously: each shape is really there. */
    const uint32_t d = (uint32_t)wing;
    if (!(flags & WF_FADE)) {
        static const struct { int gx, y, shape; } spots[] = {
            { -40, 10, 0 }, { -11, 45, 2 }, { -1, 60, 3 }, { 520, 215, 4 }, { 491, 250, 6 }, { 480, 263, 7 },
        };
        for (size_t i = 0; i < sizeof spots / sizeof spots[0]; i++) {
            const uint32_t x = (uint32_t)(spots[i].gx < 0 ? spots[i].gx + wing : spots[i].gx - 480 + wing);
            if (x >= 2u * d) continue;
            /* RGB only: without a clear the frame's alpha (stencil) stays 0 under the shapes. */
            if ((c[(uint32_t)spots[i].y * GE_WIDE_CANVAS_W + x] ^ k_wide_shapes[spots[i].shape].c1) & 0x00FFFFFFu) {
                fprintf(stderr, "wide_fill: %s guest (%d,%d) is %08x, not shape %d\n", name, spots[i].gx,
                        spots[i].y, (unsigned)c[(uint32_t)spots[i].y * GE_WIDE_CANVAS_W + x], spots[i].shape);
                bad++;
            }
        }
        /* The sprite from -11.25 covers guest column -11, whose centre is inside it, not -12. */
        if (d >= 12u && !((c[45u * GE_WIDE_CANVAS_W + d - 12u] ^ k_wide_shapes[2].c1) & 0x00FFFFFFu)) {
            fprintf(stderr, "wide_fill: %s sprite reaches guest column -12\n", name);
            bad++;
        }
    }
    return bad;
}

/* Wing hooks of a fake backend that records what it is handed; the guest's own draws are
 * declined, so the software rasterizer draws the authentic frame. */
static GeVtx s_cap_auth[3][3], s_cap_wing[3][3];
static int s_cap_cols[3][2], s_cap_nauth, s_cap_nwing;
static int cap_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)persp;
    if (s_cap_nauth < 3) { s_cap_auth[s_cap_nauth][0] = *a; s_cap_auth[s_cap_nauth][1] = *b; s_cap_auth[s_cap_nauth][2] = *c; }
    s_cap_nauth++;
    return 0;
}
static int cap_sprite(const GeVtx *a, const GeVtx *b, int persp) {
    (void)persp;
    if (s_cap_nauth < 3) { s_cap_auth[s_cap_nauth][0] = *a; s_cap_auth[s_cap_nauth][1] = *b; }
    s_cap_nauth++;
    return 0;
}
static int cap_wing_tri(uint32_t fb, int x0, int x1, const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)fb; (void)persp;
    if (s_cap_nwing < 3) {
        s_cap_wing[s_cap_nwing][0] = *a; s_cap_wing[s_cap_nwing][1] = *b; s_cap_wing[s_cap_nwing][2] = *c;
        s_cap_cols[s_cap_nwing][0] = x0; s_cap_cols[s_cap_nwing][1] = x1;
    }
    s_cap_nwing++;
    return 1;
}
static int cap_wing_sprite(uint32_t fb, int x0, int x1, const GeVtx *a, const GeVtx *b, int persp) {
    (void)fb; (void)persp;
    if (s_cap_nwing < 3) {
        s_cap_wing[s_cap_nwing][0] = *a; s_cap_wing[s_cap_nwing][1] = *b;
        s_cap_cols[s_cap_nwing][0] = x0; s_cap_cols[s_cap_nwing][1] = x1;
    }
    s_cap_nwing++;
    return 1;
}

static void test_ge_wide_capture(uint8_t *vram) {
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = cap_tri;
    hooks.sprite = cap_sprite;
    hooks.flush = hook_flush;
    hooks.vram_dirty = hook_vram_dirty;
    hooks.wing_tri = cap_wing_tri;
    hooks.wing_sprite = cap_wing_sprite;
    s_cap_nauth = s_cap_nwing = 0;
    ge_set_gpu_hooks(&hooks);
    run_wide_list(WIDE_D, WF_CAPTURE, vram);
    ge_set_gpu_hooks(NULL);
    const int d = WIDE_D;
    expect(s_cap_nauth == 3 && s_cap_nwing == 3, "wide_fill",
           "each of the two triangles and the sprite reaches one wing hook");
    expect(ge_wide_drawn(WIDE_FB), "wide_fill", "a wing hook that draws marks the canvas drawn");
    if (s_cap_nauth != 3 || s_cap_nwing != 3) { ge_wide_set_wing(0); return; }
    int off_grid = 0;
    for (int t = 0; t < 2; t++) {
        const int shift = t == 0 ? d : d - 480;
        expect(s_cap_cols[t][0] == (t == 0 ? 0 : d) && s_cap_cols[t][1] == (t == 0 ? d - 1 : 2 * d - 1),
               "wide_fill", "a wing hook gets its wing's canvas columns");
        for (int i = 0; i < 3; i++) {
            const float x = s_cap_auth[t][i].x;
            const float want = floorf(x * 16.0f + 0.375f) / 16.0f + (float)shift;
            off_grid |= x * 16.0f != floorf(x * 16.0f);
            if (s_cap_wing[t][i].x != want || s_cap_wing[t][i].y != s_cap_auth[t][i].y) {
                fprintf(stderr, "wide_fill: wing vertex x %.6f, want %.6f (guest %.6f)\n",
                        (double)s_cap_wing[t][i].x, (double)want, (double)x);
                expect(0, "wide_fill", "a wing triangle is the guest's, snapped to 28.4 and shifted");
            }
        }
    }
    expect(!off_grid, "wide_fill", "the projection leaves a corner off the 28.4 grid");
    expect(s_cap_cols[2][0] == 0 && s_cap_cols[2][1] == d - 1, "wide_fill", "the sprite reaches the left wing");
    for (int i = 0; i < 2; i++)
        expect(s_cap_wing[2][i].x == floorf(s_cap_auth[2][i].x * 16.0f + 0.375f) / 16.0f + (float)d, "wide_fill",
               "a transform sprite's corners are snapped to 28.4, then shifted");
    ge_wide_set_wing(0);
}

static uint32_t wide_word_identity(uint32_t word, int fmt) {
    (void)fmt;
    return word;
}

/* ge_wide_picture for WIDE_FB, given the frame in `vram` (stride 512, 8888): the left wing, the
 * frame's 480 columns and the right wing, the wings the canvas's (want_wings) or 0. */
static int wide_check_picture(int wing, const uint32_t *vram, int want_wings) {
    const int cols = 480 + 2 * wing;
    uint32_t *frame = (uint32_t *)malloc(480u * 272u * 4u);
    uint32_t *pic = (uint32_t *)malloc((size_t)cols * 272u * 4u);
    const uint32_t *cv = ge_wide_canvas(WIDE_FB, NULL);
    int ok = frame && pic && (cv || !want_wings);
    if (ok) {
        for (uint32_t y = 0; y < 272u; y++)
            for (uint32_t x = 0; x < 480u; x++) frame[y * 480u + x] = vram[y * 512u + x];
        ok = ge_wide_picture(WIDE_FB, frame, pic, wide_word_identity) == cols;
    }
    for (int y = 0; ok && y < 272; y++)
        for (int x = 0; x < cols; x++) {
            uint32_t want;
            if (x < wing) want = want_wings ? cv[y * 512 + x] : 0u;
            else if (x < wing + 480) want = frame[y * 480 + x - wing];
            else want = want_wings ? cv[y * 512 + x - 480] : 0u;
            if (pic[(size_t)y * (size_t)cols + (size_t)x] != want) {
                fprintf(stderr, "wide_fill: picture (%d,%d) = %08x, want %08x\n", x, y,
                        (unsigned)pic[(size_t)y * (size_t)cols + (size_t)x], (unsigned)want);
                ok = 0;
                break;
            }
        }
    free(frame);
    free(pic);
    return ok;
}

static void test_ge_wide_fill(void) {
    /* Window sizes and the wing each gives. The PSP's 480x272 is 30:17,
     * which a 16:9 window widens by under 4 pixels, so 16:9 has no wings. */
    static const struct { int w, h, wing; const char *name; } aspects[] = {
        { 1440, 1080, 0, "4:3" }, { 1920, 1080, 0, "16:9" },
        { 2520, 1080, WIDE_D, "21:9" }, { 3840, 1080, 240, "32:9" },
    };
    for (size_t i = 0; i < sizeof aspects / sizeof aspects[0]; i++)
        expect(ge_wide_wing_for(aspects[i].w, aspects[i].h) == aspects[i].wing, "wide_fill",
               "the wing width for this window");
    expect(ge_wide_wing_for(1280, 1024) == 0, "wide_fill", "a window narrower than 30:17 has no wings");
    expect(ge_wide_wing_for(7680, 1080) == GE_WIDE_MAX_WING, "wide_fill", "the wing is capped");
    expect(ge_wide_set_wing(77) == 76 && ge_wide_set_wing(0) == 0, "wide_fill",
           "a wing width rounds down to a multiple of 4");
    /* Picture shape (#4966): Adaptive follows the window; 16:9, 21:9 and 32:9 give the chosen
     * shape's wing width regardless of the window's dimensions (0, 76 and 240, each <= 256). */
    for (size_t i = 0; i < sizeof aspects / sizeof aspects[0]; i++) {
        expect(ge_wide_wing_for_shape(0, aspects[i].w, aspects[i].h) == aspects[i].wing,
               "wide_fill", "Adaptive picture shape matches window wing width");
        expect(ge_wide_wing_for_shape(1, aspects[i].w, aspects[i].h) == 0,
               "wide_fill", "16:9 picture shape gives 0-pixel wings on every window");
        expect(ge_wide_wing_for_shape(2, aspects[i].w, aspects[i].h) == WIDE_D,
               "wide_fill", "21:9 picture shape gives 76-pixel wings on every window");
        expect(ge_wide_wing_for_shape(3, aspects[i].w, aspects[i].h) == 240,
               "wide_fill", "32:9 picture shape gives 240-pixel wings on every window");
    }
    expect(ge_wide_wing_for_shape(2, 1280, 720) == WIDE_D &&
           ge_wide_wing_for_shape(3, 1280, 720) == 240,
           "wide_fill", "21:9 and 32:9 on a 16:9 window give the chosen wing widths");
    expect(ge_wide_wing_for_shape(0, 7680, 1080) == GE_WIDE_MAX_WING,
           "wide_fill", "Adaptive picture shape keeps the 256-pixel wing cap");

    uint8_t *off = (uint8_t *)malloc(WIDE_VRAM_SIZE), *on = (uint8_t *)malloc(WIDE_VRAM_SIZE);
    if (!off || !on) { expect(0, "wide_fill", "no memory"); free(off); free(on); return; }
    for (size_t a = 0; a < sizeof aspects / sizeof aspects[0]; a++) {
        const int wing = ge_wide_wing_for(aspects[a].w, aspects[a].h);
        for (int fade = 0; fade < 2; fade++) {
            const int flags = fade ? WF_FADE : 0;
            run_wide_list(0, flags, off);
            expect(!ge_wide_canvas(WIDE_FB, NULL) && !ge_wide_drawn(WIDE_FB), "wide_fill",
                   "Fill off makes no canvas");
            run_wide_list(wing, flags, on);
            if (memcmp(off, on, WIDE_VRAM_SIZE)) {
                fprintf(stderr, "wide_fill: %s (wing %d) changed guest VRAM (fade=%d)\n",
                        aspects[a].name, wing, fade);
                expect(0, "wide_fill", "Fill leaves guest VRAM and the authentic frame unchanged");
            }
            uint32_t bar;
            memcpy(&bar, on + (120u * 512u + 240u) * 4u, 4u);
            expect(fade || bar == WIDE_BAR, "wide_fill", "the bar is in the frame");
            if (!wing) {
                expect(!ge_wide_canvas(WIDE_FB, NULL) && !ge_wide_drawn(WIDE_FB), "wide_fill",
                       "a 4:3 or 16:9 window makes no canvas");
                continue;
            }
            expect(ge_wide_drawn(WIDE_FB), "wide_fill", "Fill on draws the canvas");
            expect(!wide_check_canvas(aspects[a].name, wing, flags, (const uint32_t *)off), "wide_fill",
                   "the wings hold the quad, the shapes where a wider screen puts them, and the clear");
            ge_wide_shown(WIDE_FB);
            ge_wide_note_display(WIDE_FB);
            expect(ge_wide_drawn(WIDE_FB) &&
                   !wide_check_canvas(aspects[a].name, wing, flags, (const uint32_t *)off), "wide_fill",
                   "a frame presented again, with no draw in between, keeps its wings");
            expect(wide_check_picture(wing, (const uint32_t *)on, 1), "wide_fill",
                   "the software picture is the left wing, the frame and the right wing");
            if (!fade) {
                /* The next frame draws its shapes with no clear: its first draw into the shown
                 * buffer clears the canvas, so it holds this frame's shapes on black, not the
                 * last frame's. */
                memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
                ge_wide_note_display(WIDE_FB);
                build_wide_list(WF_NOCLEAR);
                expect(ge_run_list(LIST_WIDE, 0) == 0, "wide_fill", "list did not reach END");
                expect(ge_wide_drawn(WIDE_FB), "wide_fill", "the next frame's wing draws mark it drawn");
                expect(!wide_check_canvas(aspects[a].name, wing, WF_NOCLEAR, (const uint32_t *)SR_HOST(WIDE_VRAM)),
                       "wide_fill", "a shown canvas is cleared by the next frame's first draw");
                ge_wide_shown(WIDE_FB);
                memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
                build_wide_list(WF_NARROW);
                expect(ge_run_list(LIST_WIDE, 0) == 0, "wide_fill", "list did not reach END");
                expect(!ge_wide_drawn(WIDE_FB), "wide_fill",
                       "a frame that draws no wing primitive leaves the canvas undrawn (shown black)");
                const uint32_t *cv = ge_wide_canvas(WIDE_FB, NULL);
                int black = cv != NULL;
                for (size_t i = 0; black && i < (size_t)GE_WIDE_CANVAS_W * 272u; i++) black = cv[i] == 0u;
                expect(black, "wide_fill",
                       "a new frame's first draw, even one that reaches no wing, clears the shown canvas");
                expect(wide_check_picture(wing, (const uint32_t *)SR_HOST(WIDE_VRAM), 0), "wide_fill",
                       "a new frame that draws no wing shows black wings in the software picture");
            }
            ge_wide_set_wing(0);
        }
    }
    run_wide_list(WIDE_D, WF_NARROW, on);
    expect(!ge_wide_canvas(WIDE_FB, NULL) && !ge_wide_drawn(WIDE_FB), "wide_fill",
           "a scissor narrower than the screen keeps every draw out of the wings");
    ge_wide_set_wing(0);

    /* Host-only: the wing passes charge no GE time. */
    ge_timing_set_enabled(1);   /* off in this test otherwise */
    run_wide_list(0, 0, off);
    const double clk_off = ge_timing_run_clk();
    run_wide_list(240, 0, on);
    const double clk_on = ge_timing_run_clk();
    ge_wide_set_wing(0);
    ge_timing_set_enabled(0);
    if (!(clk_off > 0.0 && clk_on == clk_off)) {
        fprintf(stderr, "wide_fill: GE clock %.3f with Fill off, %.3f with Fill on\n", clk_off, clk_on);
        expect(0, "wide_fill", "Fill charges no GE time");
    }

    test_ge_wide_capture(on);
    free(off);
    free(on);
}

/* A whole-screen effect drawn in strips (#5870). Each case draws WIDE_BG over the screen, then its
 * strips. A case with colours must leave each wing as one sprite over the whole screen in that colour
 * leaves it, blended once; a case with none must leave both wings as the background clear did, or,
 * where the frame was shown between two strips (SM_SHOWN), black: a new frame has begun. */
#define STRIP_C 0x80c08040u   /* half transparent, so an effect drawn twice shows */
enum { SM_CLEAR = 1, SM_SHORT = 2, SM_ADD = 4, SM_THEN = 8, SM_TEX = 16, SM_MASK = 32, SM_TRI = 64, SM_XFORM = 128, SM_SHOWN = 256,
       SM_LOW = 512, SM_SMALL = 1024, SM_OTHER = 2048, SM_TEST = 4096, SM_LINE = 8192,
       SM_TALL = 16384, SM_PICTURE = 32768, SM_BAR = 65536, SM_TILE = 131072,
       SM_POINT = 1 << 18, SM_COPY = 1 << 19, SM_NAN = 1 << 20, SM_OFF = 1 << 21, SM_HIGH = 1 << 22, SM_MIP = 1 << 23,
       SM_ROW = 1 << 24, SM_COLUMN = 1 << 25 };
typedef struct { float x0, x1; int s0, s1; uint32_t c; int mode; } WideStrip;   /* s0..s1: its clip columns */
typedef struct { const char *name; uint32_t left, right; int n; WideStrip s[8]; } WideStripCase;
static const WideStripCase k_wide_strip_cases[] = {
    { "eight strips, each with its own clip area",
      STRIP_C, STRIP_C, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, 0 },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 } } },
    { "a whole-screen sprite through eight clip areas",
      STRIP_C, STRIP_C, 8, {
      { 0.0f, 480.0f, 0, 63, STRIP_C, 0 },
      { 0.0f, 480.0f, 64, 127, STRIP_C, 0 },
      { 0.0f, 480.0f, 128, 191, STRIP_C, 0 },
      { 0.0f, 480.0f, 192, 255, STRIP_C, 0 },
      { 0.0f, 480.0f, 256, 319, STRIP_C, 0 },
      { 0.0f, 480.0f, 320, 383, STRIP_C, 0 },
      { 0.0f, 480.0f, 384, 447, STRIP_C, 0 },
      { 0.0f, 480.0f, 448, 479, STRIP_C, 0 } } },
    { "eight strips under the screen's clip area",
      STRIP_C, STRIP_C, 8, {
      { 0.0f, 64.0f, 0, 479, STRIP_C, 0 },
      { 64.0f, 128.0f, 0, 479, STRIP_C, 0 },
      { 128.0f, 192.0f, 0, 479, STRIP_C, 0 },
      { 192.0f, 256.0f, 0, 479, STRIP_C, 0 },
      { 256.0f, 320.0f, 0, 479, STRIP_C, 0 },
      { 320.0f, 384.0f, 0, 479, STRIP_C, 0 },
      { 384.0f, 448.0f, 0, 479, STRIP_C, 0 },
      { 448.0f, 512.0f, 0, 479, STRIP_C, 0 } } },
    { "eight strips from right to left",
      STRIP_C, STRIP_C, 8, {
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 } } },
    /* Fill policy: ENHANCEMENT_CONTRACT.md 10.8. Pixel coverage: PSP-GE-FAMILY-003. */
    { "a small texture replaces the vertex colour",
      STRIP_C, STRIP_C, 3, {
      { 0.5f, 160.0f, 0, 159, WIDE_BAR, SM_SMALL },
      { 160.0f, 320.0f, 160, 319, WIDE_BAR, SM_SMALL },
      { 320.0f, 479.75f, 320, 479, WIDE_BAR, SM_SMALL } } },
    { "two players with the same tint",
      0u, 0u, 2, {
      { 0.0f, 240.0f, 0, 239, STRIP_C, 0 },
      { 240.0f, 480.0f, 240, 479, STRIP_C, 0 } } },
    { "a gradient changes colour between strips",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, 0x8010e040u, 0 },
      { 64.0f, 128.0f, 64, 127, 0x8028c840u, 0 },
      { 128.0f, 192.0f, 128, 191, 0x8040b040u, 0 },
      { 192.0f, 256.0f, 192, 255, 0x80589840u, 0 },
      { 256.0f, 320.0f, 256, 319, 0x80708040u, 0 },
      { 320.0f, 384.0f, 320, 383, 0x80886840u, 0 },
      { 384.0f, 448.0f, 384, 447, 0x80a05040u, 0 },
      { 448.0f, 512.0f, 448, 479, 0x80b83840u, 0 } } },
    { "eight clear-mode strips, each with its own clip area",
      STRIP_C, STRIP_C, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, SM_CLEAR },
      { 64.0f, 128.0f, 64, 127, STRIP_C, SM_CLEAR },
      { 128.0f, 192.0f, 128, 191, STRIP_C, SM_CLEAR },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_CLEAR },
      { 256.0f, 320.0f, 256, 319, STRIP_C, SM_CLEAR },
      { 320.0f, 384.0f, 320, 383, STRIP_C, SM_CLEAR },
      { 384.0f, 448.0f, 384, 447, STRIP_C, SM_CLEAR },
      { 448.0f, 512.0f, 448, 479, STRIP_C, SM_CLEAR } } },
    { "one sprite from half a pixel",
      STRIP_C, STRIP_C, 1, {
      { 0.5f, 480.0f, 0, 479, STRIP_C, 0 } } },
    { "one sprite that ends in the last pixel's far half",
      STRIP_C, STRIP_C, 1, {
      { 0.0f, 479.75f, 0, 479, STRIP_C, 0 } } },
    { "one sprite that starts past the first pixel's centre",
      0u, 0u, 1, {
      { 0.75f, 480.0f, 0, 479, STRIP_C, 0 } } },
    { "a menu's clip area",
      0u, 0u, 1, {
      { 0.0f, 480.0f, 100, 163, STRIP_C, SM_SHORT } } },
    /* Fill rules in ENHANCEMENT_CONTRACT.md section 10.8 (#5870). */
    { "a full-width menu clipped to part of the screen height",
      0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 479, STRIP_C, SM_SHORT } } },
    { "a full-width menu clipped to the lower part of the screen",
      0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 479, STRIP_C, SM_LOW } } },
    { "one small texture over the screen", STRIP_C, STRIP_C, 1, {
      { 0.5f, 479.75f, 0, 479, WIDE_BAR, SM_SMALL } } },
    { "a small view into the picture", 0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 479, STRIP_C, SM_SMALL | SM_PICTURE } } },
    { "a different texture with the same texels", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_SMALL }, { 160, 480, 0, 479, STRIP_C, SM_SMALL | SM_OTHER } } },
    { "a change of alpha test", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, 0 }, { 160, 480, 0, 479, STRIP_C, SM_TEST } } },
    { "a line between strips", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_LINE }, { 160, 480, 0, 479, STRIP_C, 0 } } },
    { "a point between strips", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_POINT }, { 160, 480, 0, 479, STRIP_C, 0 } } },
    { "a block transfer between strips", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_COPY }, { 160, 480, 0, 479, STRIP_C, 0 } } },
    { "a sprite with no position between strips", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_NAN }, { 160, 480, 0, 479, STRIP_C, 0 } } },
    { "a sprite off the screen between strips", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_OFF }, { 160, 480, 0, 479, STRIP_C, 0 } } },
    { "menu boxes with different top edges", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_HIGH }, { 160, 480, 0, 479, STRIP_C, 0 } } },
    { "a small texture with mip levels", 0u, 0u, 1, {
      { 0, 480, 0, 479, STRIP_C, SM_SMALL | SM_MIP } } },
    { "menu boxes with different bottom edges", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, 0 }, { 160, 480, 0, 479, STRIP_C, SM_TALL } } },
    { "top and bottom letterbox bars", 0u, 0u, 2, {
      { 0, 480, 0, 479, STRIP_C, SM_BAR }, { 0, 480, 0, 479, STRIP_C, SM_BAR | SM_LOW } } },
    { "a map of four tiles", 0u, 0u, 4, {
      { 0, 240, 0, 479, STRIP_C, SM_SMALL | SM_TILE }, { 240, 480, 0, 479, STRIP_C, SM_SMALL | SM_TILE },
      { 0, 240, 0, 479, STRIP_C, SM_SMALL | SM_TILE | SM_LOW },
      { 240, 480, 0, 479, STRIP_C, SM_SMALL | SM_TILE | SM_LOW } } },
    { "the last textured strip never comes", 0u, 0u, 2, {
      { 0, 160, 0, 479, STRIP_C, SM_SMALL }, { 160, 320, 0, 479, STRIP_C, SM_SMALL } } },
    { "one textured whole-screen sprite",
      0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 479, STRIP_C, SM_TEX } } },
    { "a texture 128 texels wide and 4 high", 0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 479, STRIP_C, SM_TEX | SM_ROW } } },
    { "a texture 4 texels wide and 128 high", 0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 479, STRIP_C, SM_TEX | SM_COLUMN } } },
    { "a panel over the left edge, full height",
      0u, 0u, 1, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 } } },
    { "one half of a split screen",
      0u, 0u, 1, {
      { 0.0f, 480.0f, 0, 239, STRIP_C, 0 } } },
    { "strips that stop before the right edge",
      0u, 0u, 7, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, 0 },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 } } },
    { "strips with a gap of one pixel",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 193.0f, 256.0f, 192, 255, STRIP_C, 0 },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 } } },
    { "a row of buttons clipped to part of the height",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, SM_SHORT },
      { 64.0f, 128.0f, 64, 127, STRIP_C, SM_SHORT },
      { 128.0f, 192.0f, 128, 191, STRIP_C, SM_SHORT },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_SHORT },
      { 256.0f, 320.0f, 256, 319, STRIP_C, SM_SHORT },
      { 320.0f, 384.0f, 320, 383, STRIP_C, SM_SHORT },
      { 384.0f, 448.0f, 384, 447, STRIP_C, SM_SHORT },
      { 448.0f, 512.0f, 448, 479, STRIP_C, SM_SHORT } } },
    { "strips whose blend changes half way",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, 0 },
      { 256.0f, 320.0f, 256, 319, STRIP_C, SM_ADD },
      { 320.0f, 384.0f, 320, 383, STRIP_C, SM_ADD },
      { 384.0f, 448.0f, 384, 447, STRIP_C, SM_ADD },
      { 448.0f, 512.0f, 448, 479, STRIP_C, SM_ADD } } },
    { "strips with another sprite in between",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_THEN },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 } } },
    { "strips whose colour mask changes half way",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, 0 },
      { 256.0f, 320.0f, 256, 319, STRIP_C, SM_MASK },
      { 320.0f, 384.0f, 320, 383, STRIP_C, SM_MASK },
      { 384.0f, 448.0f, 384, 447, STRIP_C, SM_MASK },
      { 448.0f, 512.0f, 448, 479, STRIP_C, SM_MASK } } },
    { "strips with a triangle in between",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_TRI },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 } } },
    { "strips with a transform-mode sprite in between",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_XFORM },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 } } },
    { "strips with a shown frame in between",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, 0 },
      { 64.0f, 128.0f, 64, 127, STRIP_C, 0 },
      { 128.0f, 192.0f, 128, 191, STRIP_C, 0 },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_SHOWN },
      { 256.0f, 320.0f, 256, 319, STRIP_C, 0 },
      { 320.0f, 384.0f, 320, 383, STRIP_C, 0 },
      { 384.0f, 448.0f, 384, 447, STRIP_C, 0 },
      { 448.0f, 512.0f, 448, 479, STRIP_C, 0 } } },
    { "textured strips",
      0u, 0u, 8, {
      { 0.0f, 64.0f, 0, 63, STRIP_C, SM_TEX },
      { 64.0f, 128.0f, 64, 127, STRIP_C, SM_TEX },
      { 128.0f, 192.0f, 128, 191, STRIP_C, SM_TEX },
      { 192.0f, 256.0f, 192, 255, STRIP_C, SM_TEX },
      { 256.0f, 320.0f, 256, 319, STRIP_C, SM_TEX },
      { 320.0f, 384.0f, 320, 383, STRIP_C, SM_TEX },
      { 384.0f, 448.0f, 384, 447, STRIP_C, SM_TEX },
      { 448.0f, 512.0f, 448, 479, STRIP_C, SM_TEX } } },
};
#define WIDE_NSTRIPS (sizeof k_wide_strip_cases / sizeof k_wide_strip_cases[0])

/* Run the strips with wing width `wing`; copy guest VRAM and, with Fill on, the canvas. */
static void run_wide_strips(int wing, const WideStrip *s, int n, uint8_t *vram, uint32_t *canvas) {
    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float ident44[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const uint32_t through = (7u << 2) | (3u << 7) | (1u << 23);   /* 8888 colour, float position, through */
    memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
    ge_wide_set_wing(0);   /* no canvas is left from the last run */
    expect(ge_wide_set_wing(wing) == wing, "wide_strips", "the wing width is taken as given");
    ge_wide_note_display(WIDE_FB);
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
    W(0x10, 0x080000u);
    W(0x13, 0u);
    W(0x9C, WIDE_FB & 0x00FFFFFFu);
    W(0x9D, 512u);
    W(0xD2, 3u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 479u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0xD6, 0u);
    W(0xD7, 0xFFFFu);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0x50, 0u);
    W(0xE8, 0u);
    W(0xE9, 0u);
    wide_matrix(0x3A, ident43, 12);                             /* SM_XFORM's: clip space is the screen */
    wide_matrix(0x3C, ident43, 12);
    wide_matrix(0x3E, ident44, 16);
    W(0x42, f24(240.0f)); W(0x43, f24(-136.0f)); W(0x44, f24(-32000.0f));
    W(0x45, f24(2048.0f)); W(0x46, f24(2048.0f)); W(0x47, f24(32767.5f));
    W(0x4C, (2048u - 240u) << 4);
    W(0x4D, (2048u - 136u) << 4);
    W(0x12, through);
    uint32_t at = s_wide_vc;
    wide_vtx(WIDE_BG, 0.0f, 0.0f);
    wide_vtx(WIDE_BG, 480.0f, 272.0f);
    W(0xD3, 0x301u);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | 2u);
    for (int i = 0; i < n; i++) {
        W(0xE8, (s[i].mode & SM_MASK) ? 0x0000FFu : 0u);        /* red stays as it is */
        W(0xD3, (s[i].mode & SM_CLEAR) ? 0x301u : 0u);
        W(0x21, 1u);
        W(0xDF, (s[i].mode & SM_ADD) ? 0xA2u : 0x32u);          /* source alpha, then 1 - alpha or FIX */
        W(0x1E, (s[i].mode & (SM_TEX | SM_SMALL)) ? 1u : 0u);
        if (s[i].mode & (SM_TEX | SM_SMALL)) {
            const uint32_t tex = (s[i].mode & SM_PICTURE) ? WIDE_FB + 16u :
                                 WIDE_VRAM + ((s[i].mode & SM_OTHER) ? 0x190000u : 0x180000u);
            if (!(s[i].mode & SM_PICTURE))
                for (int j = 0; j < 128 * 128; j++) ((uint32_t *)SR_HOST(tex))[j] = STRIP_C;
            W(0xA0, tex & 0xFFFFFFu);
            W(0xA8, ((tex >> 8) & 0xFF0000u) | ((s[i].mode & SM_SMALL) ? 4u : 128u));
            W(0xB8, (s[i].mode & SM_SMALL) ? 0x202u : (s[i].mode & SM_ROW) ? 0x207u :
                    (s[i].mode & SM_COLUMN) ? 0x702u : 0x707u);
            W(0xC2, (s[i].mode & SM_MIP) ? 1u << 16 : 0u); W(0xC3, 3u);
            W(0xC6, (s[i].mode & SM_MIP) ? 4u : 0u); W(0xC7, 0u);
            W(0xA1, tex & 0xFFFFFFu); W(0xA9, ((tex >> 8) & 0xFF0000u) | 4u); W(0xB9, 0x101u);
            W(0xC9, (s[i].mode & SM_PICTURE) ? 0u : 0x103u);   /* replace with RGBA */
        }
        W(0xD4, ((s[i].mode & SM_LOW) ? 72u << 10 : 0u) | (uint32_t)s[i].s0);
        W(0xD5, ((s[i].mode & SM_SHORT) ? 200u << 10 : 271u << 10) | (uint32_t)s[i].s1);
        at = s_wide_vc;
        const float height = (s[i].mode & SM_BAR) ? 32.0f : (s[i].mode & SM_TILE) ? 136.0f :
                             (s[i].mode & SM_TALL) ? 280.0f : 272.0f;
        const float top = (s[i].mode & SM_LOW) ? 272.0f - height : 0.0f;
        wide_vtx(s[i].c, s[i].x0, (s[i].mode & SM_HIGH) ? top - 8.0f : top);
        wide_vtx(s[i].c, s[i].x1, top + height);
        W(0x22, (s[i].mode & SM_TEST) ? 1u : 0u);
        W(0xDB, 1u);   /* always pass */
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (6u << 16) | 2u);
        if (s[i].mode & SM_LINE) {
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (1u << 16) | 2u);
        }
        if (s[i].mode & SM_POINT) {
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, 1u);
        }
        if (s[i].mode & SM_COPY) {                              /* bytes that no picture holds */
            W(0xB2, 0x1A0000u); W(0xB3, (0x04u << 16) | 64u);
            W(0xB4, 0x1C0000u); W(0xB5, (0x04u << 16) | 64u);
            W(0xEB, 0u); W(0xEC, 0u); W(0xEE, 0u); W(0xEA, 1u);
        }
        if (s[i].mode & (SM_NAN | SM_OFF)) {
            const float x = (s[i].mode & SM_NAN) ? NAN : 500.0f;
            at = s_wide_vc;
            wide_vtx(STRIP_C, x, 0.0f);
            wide_vtx(STRIP_C, x + 10.0f, 272.0f);
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (6u << 16) | 2u);
        }
        if (s[i].mode & SM_THEN) {
            at = s_wide_vc;
            wide_vtx(WIDE_BAR, 200.0f, 100.0f);
            wide_vtx(WIDE_BAR, 210.0f, 110.0f);
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (6u << 16) | 2u);
        }
        if (s[i].mode & SM_TRI) {
            at = s_wide_vc;
            wide_vtx(WIDE_BAR, 200.0f, 100.0f);
            wide_vtx(WIDE_BAR, 210.0f, 100.0f);
            wide_vtx(WIDE_BAR, 200.0f, 110.0f);
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (3u << 16) | 3u);
        }
        if (s[i].mode & SM_XFORM) {
            at = s_wide_vc;
            wide_vtx(WIDE_BAR, (200.0f - 240.0f) / 240.0f, (136.0f - 100.0f) / 136.0f);
            wide_vtx(WIDE_BAR, (210.0f - 240.0f) / 240.0f, (136.0f - 110.0f) / 136.0f);
            W(0x12, through & ~(1u << 23));
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (6u << 16) | 2u);
            W(0x12, through);
        }
        if (s[i].mode & SM_SHOWN) {                             /* the rest is the next frame, in the same buffer */
            W(0x0F, 0u);
            W(0x0C, 0u);
            expect(ge_run_list(LIST_WIDE, 0) == 0, "wide_strips", "list did not reach END");
            ge_wide_shown(WIDE_FB);
            s_pc = LIST_WIDE;
        }
    }
    W(0xE8, 0u);
    W(0xD3, 0u);
    W(0x21, 0u);
    W(0x1E, 0u);
    W(0x0F, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, "wide_strips", "list did not reach END");
    memcpy(vram, SR_HOST(WIDE_VRAM), WIDE_VRAM_SIZE);
    const uint32_t *c = ge_wide_canvas(WIDE_FB, NULL);
    expect((c != NULL) == (wing != 0), "wide_strips", "Fill on draws the canvas, Fill off makes none");
    if (c && canvas) memcpy(canvas, c, (size_t)GE_WIDE_CANVAS_W * 272u * 4u);
}

static void test_ge_wide_strips(void) {
    const size_t px = (size_t)GE_WIDE_CANVAS_W * 272u;
    uint8_t *off = (uint8_t *)malloc(WIDE_VRAM_SIZE), *on = (uint8_t *)malloc(WIDE_VRAM_SIZE);
    uint32_t *got = (uint32_t *)malloc(px * 4u), *want[2] = { (uint32_t *)malloc(px * 4u), (uint32_t *)malloc(px * 4u) };
    for (size_t k = 0; off && on && got && want[0] && want[1] && k < WIDE_NSTRIPS; k++) {
        const WideStripCase *c = &k_wide_strip_cases[k];
        for (int side = 0; side < 2; side++) {   /* one sprite over the screen, or the background alone */
            const uint32_t colour = side ? c->right : c->left;
            const WideStrip one = { 0.0f, 480.0f, 0, 479, colour, c->s[0].mode & ~SM_SMALL };
            run_wide_strips(WIDE_D, &one, colour ? 1 : 0, on, want[side]);
            if (c->s[3].mode & SM_SHOWN) memset(want[side], 0, px * 4u);
        }
        run_wide_strips(0, c->s, c->n, off, NULL);
        run_wide_strips(WIDE_D, c->s, c->n, on, got);
        expect(memcmp(off, on, WIDE_VRAM_SIZE) == 0, "wide_strips", "Fill leaves guest VRAM unchanged");
        if (c->s[0].c != c->s[c->n - 1].c)
            expect(((uint32_t *)on)[0] != ((uint32_t *)on)[479], "wide_strips", "the gradient stays in the frame");
        size_t bad = 0;
        for (size_t i = 0; i < px; i++) {
            const size_t x = i % GE_WIDE_CANVAS_W;
            const uint32_t w = want[x >= WIDE_D][i];
            if (got[i] == w) continue;
            if (!bad++) fprintf(stderr, "wide_strips: %s: canvas (%zu,%zu) = %08x, want %08x\n", c->name, x,
                                i / GE_WIDE_CANVAS_W, (unsigned)got[i], (unsigned)w);
        }
        expect(bad == 0, "wide_strips", c->name);
    }
    expect(off && on && got && want[0] && want[1], "wide_strips", "no memory");
    ge_wide_set_wing(0);
    free(off); free(on); free(got); free(want[0]); free(want[1]);
}

/* A textured transform-mode sprite with corners off the pixel grid (#5938): it covers the pixel
 * centres inside its corners and samples there, on both sides of the screen's left and top edge,
 * the rule a through-mode sprite follows (ge_sprite_axis). From -0.5 to 20 with one texel per pixel
 * and texel 0.25 at the corner, pixel k samples texel k + 1. The texel is not measured on a PSP; which
 * pixels are covered is, for w 1 as here (PSP-GE-FAMILY-003, #5832), and by that rule these corners
 * cover the same ones. */
static void test_ge_sprite_transform_corners(void) {
    enum { N = 32 };
    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float ident44[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const uint32_t tex = WIDE_VERTS + 0x1000u;
    for (uint32_t i = 0; i < N * N; i++) MEM_W32(tex + 4u * i, 0xFF000000u | ((i / N) << 8) | (i % N));
    memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
    const float lo = -0.5f, hi = 20.0f;
    const float v[2][5] = {
        { 0.25f / N, 0.25f / N, (lo - 240.0f) / 240.0f, (136.0f - lo) / 136.0f, 0.0f },
        { 20.75f / N, 20.75f / N, (hi - 240.0f) / 240.0f, (136.0f - hi) / 136.0f, 0.0f },
    };
    memcpy(SR_HOST(WIDE_VERTS), v, sizeof v);
    s_pc = LIST_WIDE;
    W(0x10, 0x080000u);
    W(0x13, 0u);
    W(0x9C, WIDE_FB & 0x00FFFFFFu);
    W(0x9D, 512u);
    W(0xD2, 3u);
    W(0xD3, 0u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 479u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0xD6, 0u);
    W(0xD7, 0xFFFFu);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0xE8, 0u);
    W(0xE9, 0u);
    wide_matrix(0x3A, ident43, 12);
    wide_matrix(0x3C, ident43, 12);
    wide_matrix(0x3E, ident44, 16);
    W(0x42, f24(240.0f)); W(0x43, f24(-136.0f)); W(0x44, f24(-32000.0f));
    W(0x45, f24(2048.0f)); W(0x46, f24(2048.0f)); W(0x47, f24(32767.5f));
    W(0x4C, (2048u - 240u) << 4);
    W(0x4D, (2048u - 136u) << 4);
    W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, 0u); W(0x4B, 0u);
    W(0xA0, tex & 0x00FFFFFFu);
    W(0xA8, ((tex >> 8) & 0x00FF0000u) | (uint32_t)N);
    W(0xB8, (5u << 8) | 5u);
    W(0xC0, 0u); W(0xC2, 0u); W(0xC3, 3u); W(0xC6, 0u); W(0xC7, 0u); W(0xC8, 0u);
    W(0xC9, 3u | 0x100u);                       /* replace, RGBA */
    W(0x1E, 1u);
    W(0x12, 3u | (3u << 7));                    /* float UV and position, transform mode */
    prim(6u, 2u, WIDE_VERTS);
    W(0x1E, 0u);
    W(0x0F, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, "sprite_transform_corners", "list did not reach END");
    unsigned bad = 0;
    for (uint32_t y = 0; y < 24u; y++)
        for (uint32_t x = 0; x < 24u; x++) {
            const uint32_t got = MEM_R32(WIDE_FB + (y * 512u + x) * 4u);   /* alpha is the stencil: kept, 0 */
            const uint32_t want = x < 20u && y < 20u ? ((y + 1u) << 8) | (x + 1u) : 0u;
            if (got != want && !bad++)
                fprintf(stderr, "sprite_transform_corners: (%u,%u) = %08x, want %08x\n", (unsigned)x, (unsigned)y,
                        (unsigned)got, (unsigned)want);
        }
    expect(bad == 0, "sprite_transform_corners", "a sprite from -0.5 to 20 samples each pixel at its centre");
}

/* A sprite far larger than the screen (#5938) costs only the pixels the screen and the scissor let
 * through, and each of those still samples the texel the whole sprite gives it: from -30000 to 30000 at
 * one texel per pixel over a 32x32 repeating texture, pixel x samples texel (x + 30000) mod 32. The
 * limit is on the pixels shaded (ge_sprite_selftest_shaded_pixels, #3407), not on time. */
uint64_t ge_sprite_selftest_shaded_pixels(void);
static void test_ge_sprite_huge(void) {
    static const struct { uint32_t x1, y1, x2, y2; } clips[] = { { 0, 0, 479, 271 }, { 100, 50, 163, 60 } };
    const uint32_t tex = WIDE_VERTS + 0x1000u;
    const float half = 30000.0f;
    const float v[2][5] = { { 0.0f, 0.0f, -half, -half, 0.0f }, { 2.0f * half, 2.0f * half, half, half, 0.0f } };
    for (uint32_t i = 0; i < 1024u; i++) MEM_W32(tex + 4u * i, ((i / 32u + 1u) << 8) | (i % 32u + 1u));
    for (size_t k = 0; k < sizeof clips / sizeof clips[0]; k++) {
        const uint32_t area = (clips[k].x2 - clips[k].x1 + 1u) * (clips[k].y2 - clips[k].y1 + 1u);
        memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
        memcpy(SR_HOST(WIDE_VERTS), v, sizeof v);
        s_pc = LIST_WIDE;
        W(0x10, 0x080000u);
        W(0x13, 0u);
        W(0x9C, WIDE_FB & 0x00FFFFFFu);
        W(0x9D, 512u);
        W(0xD2, 3u);
        W(0xD3, 0u);
        W(0x15, 0u);
        W(0x16, (271u << 10) | 479u);
        W(0xD4, (clips[k].y1 << 10) | clips[k].x1);
        W(0xD5, (clips[k].y2 << 10) | clips[k].x2);
        for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
        W(0xE8, 0u);
        W(0xE9, 0u);
        W(0xA0, tex & 0x00FFFFFFu);
        W(0xA8, ((tex >> 8) & 0x00FF0000u) | 32u);
        W(0xB8, (5u << 8) | 5u);
        W(0xC2, 0u); W(0xC3, 3u); W(0xC6, 0u); W(0xC7, 0u); W(0xC8, 0u);
        W(0xC9, 3u);                                /* replace, RGB */
        W(0x1E, 1u);
        W(0x12, 3u | (3u << 7) | (1u << 23));       /* float UV and position, through mode */
        prim(6u, 2u, WIDE_VERTS);
        W(0x1E, 0u);
        W(0x0F, 0u);
        W(0x0C, 0u);
        const uint64_t before = ge_sprite_selftest_shaded_pixels();
        expect(ge_run_list(LIST_WIDE, 0) == 0, "sprite_huge", "list did not reach END");
        const uint64_t shaded = ge_sprite_selftest_shaded_pixels() - before;
        if (shaded != area) fprintf(stderr, "sprite_huge: %" PRIu64 " pixels shaded, want %u\n", shaded, (unsigned)area);
        expect(shaded == area, "sprite_huge", "a sprite shades only the pixels that can be seen");
        unsigned bad = 0;
        for (uint32_t y = 0; y < 272u; y++)
            for (uint32_t x = 0; x < 480u; x++) {
                const int in = x >= clips[k].x1 && x <= clips[k].x2 && y >= clips[k].y1 && y <= clips[k].y2;
                const uint32_t want = in ? (((y + 30000u) % 32u + 1u) << 8) | ((x + 30000u) % 32u + 1u) : 0u;
                uint32_t got;   /* not a guest load: one of 0x04084000 reads a GE status */
                memcpy(&got, SR_HOST(WIDE_FB + (y * 512u + x) * 4u), sizeof got);
                bad += (got & 0x00FFFFFFu) != want;
            }
        expect(bad == 0, "sprite_huge", "each visible pixel samples the whole sprite's texel");
    }
}

/* What a PSP interpolates over a triangle and along a line (#6099): the raw pictures of PSP-GE-EXACT-006, drawn from the
 * probe's own vertices. Each step of the FNV-1a 64 digest takes one pixel's red, green and blue. */
#define IP_TEX 0x08600000u
static uint32_t *s_ip_v;
static uint32_t s_ip_n;
static void ip_vert(float u, float v, uint32_t colour, float x, float y, float z) {
    uint32_t *o = s_ip_v + s_ip_n * 6u;
    memcpy(&o[0], &u, 4); memcpy(&o[1], &v, 4); o[2] = colour;
    memcpy(&o[3], &x, 4); memcpy(&o[4], &y, 4); memcpy(&o[5], &z, 4);
    s_ip_n++;
}
static void ip_prim(uint32_t type, uint32_t first) {
    const uint32_t at = WIDE_VERTS + first * 24u;
    W(0x10, (at >> 8) & 0x000F0000u); W(0x01, at & 0x00FFFFFFu); W(0x04, (type << 16) | (s_ip_n - first));
}
static void ip_begin(void) {
    memset(SR_HOST(0x04100000u), 0, 512u * 256u * 4u);
    s_ip_v = (uint32_t *)SR_HOST(WIDE_VERTS); s_ip_n = 0; s_pc = LIST_WIDE;
    W(0x13, 0u); W(0x9C, 0x100000u); W(0x9D, 512u); W(0xD2, 3u); W(0xD4, 0u); W(0xD5, (255u << 10) | 255u);
    W(0x15, 0u); W(0x16, (255u << 10) | 255u); W(0x4C, 0u); W(0x4D, 0u); W(0xD6, 0u); W(0xD7, 0xFFFFu);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);
    W(0xD3, 0u); W(0xE7, 1u); W(0xE8, 0u); W(0xE9, 0u); W(0x1E, 0u); W(0x50, 1u); W(0x12, 0x0080019Fu);
}
static uint64_t ip_digest(uint32_t w, uint32_t y0, uint32_t y1) {
    const uint32_t *fb = (const uint32_t *)SR_HOST(0x04100000u);
    uint64_t d = 0xCBF29CE484222325ull;
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = 0; x < w; x++) d = (d ^ (fb[y * 512u + x] & 0xFFFFFFu)) * 0x100000001B3ull;
    return d;
}
static void ip_check(const char *what, uint32_t w, uint32_t y0, uint32_t y1, uint64_t expected) {
    const uint64_t d = ip_digest(w, y0, y1);
    char text[128];
    snprintf(text, sizeof text, "%s: digest %016" PRIx64 ", expected %016" PRIx64, what, d, expected);
    expect(d == expected, "interpolation_psp", text);
}
/* Transform mode over the 256 x 256 picture, clip w = view z (the probe's gq_transform). */
static void ip_transform(void) {
    static const float world[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    float proj[16] = { 0 };
    proj[0] = proj[5] = proj[11] = 1.0f;
    wide_matrix(0x3A, world, 12); wide_matrix(0x3C, world, 12); wide_matrix(0x3E, proj, 16);
    W(0x42, f24(128.0f)); W(0x43, f24(128.0f)); W(0x44, 0u); W(0x45, f24(2048.0f)); W(0x46, f24(2048.0f)); W(0x47, f24(32768.0f));
    W(0x4C, (2048u - 128u) << 4); W(0x4D, (2048u - 128u) << 4); W(0x12, 0x0000019Fu);
}
static void ip_run(void) {
    W(0x0F, 0u); W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, "interpolation_psp", "a list did not reach END");
}
/* PSP-GE-EXACT-009 (#5832, comment 8194839332). Hash the published results in mantissa order.
 * Also exercise the discarded eight bits and both ends of the measured exponent range. */
static void test_ge_reciprocal(void) {
    uint64_t hash = 0xCBF29CE484222325ull;
    unsigned low = 0, high = 0, fractional = 0;
    for (unsigned m = 32768; m < 65536; m++) {
        const float w = (float)m / 32768, rw = ge_corner_rw(w);
        hash = (hash ^ (unsigned)(rw * 65536)) * 0x100000001B3ull;
        fractional += rw * 65536 != truncf(rw * 65536);
        low += ge_corner_rw((w + 255 * 0x1p-23f) / 256) != rw * 256;
        high += ge_corner_rw(w * 256) != rw / 256;
    }
    expect(hash == 0xC5FF6D4A8E7F0D33ull, "reciprocal", "32768 PSP values");
    expect(!fractional, "reciprocal", "whole mantissas");
    expect(!low, "reciprocal", "cut w before lookup");
    expect(!high, "reciprocal", "scale by exponent");
    expect(ge_corner_rw(512) == 1.0f / 512, "reciprocal", "power of two");
    expect(ge_mapped_depth(1, 5, 32768, 0) == 6553.625f, "reciprocal", "depth uses the table");
    expect(ge_mapped_depth(32771, 3, 2, 0) == 21846.5f, "reciprocal", "cut before float rounding");
    expect(ge_mapped_depth(32771.0f / 16384, 5, 240, 0) == 96.005859375f,
           "reciprocal", "cut before scaling");
    expect(ge_mapped_depth(36761.0f / 65536, 1, 61441.0f / 256, 0) == 134.62109375f,
           "reciprocal", "cut the scale product before float rounding");

    /* Synthetic boundaries from the same rule. Without the first cut x reaches 31.5.
     * Rounding the second product to float before cutting puts y at 22.5. */
    const uint32_t *fb = (const uint32_t *)SR_HOST(0x04100000u);
    ip_begin();
    ip_transform();
    W(0x42, f24(240)); W(0x43, f24(61446.0f / 256));
    W(0x4C, (2048u - 160u) << 4); W(0x4D, (2048u - 160u) << 4);
    for (unsigned k = 0; k < 4; k++)
        ip_vert(0, 0, 0xFFFFFFFFu, k & 1 ? 0 : -35089.0f * 5 / 65536, k & 2 ? 0 : -37543.0f * 5 / 65536, 5);
    ip_prim(4u, 0);
    ip_run();
    expect(!fb[23 * 512 + 31], "reciprocal", "x product");
    expect(!fb[22 * 512 + 32], "reciprocal", "y product");
    expect((fb[23 * 512 + 32] & 0xFFFFFFu) == 0xFFFFFFu, "reciprocal", "inside both edges");

    /* PSP-GE-EXACT-007 pc, probe_ge_sample.c gx_run. Only these squares light the first pixel. */
    static const unsigned lit[] = { 5, 11, 15, 29, 43, 53, 59, 71, 95, 105, 109, 111, 113 };
    ip_begin();
    ip_transform();
    for (unsigned i = 0; i < 64; i++) {
        const float w = (float)(2 * i + 3);
        for (unsigned k = 0; k < 4; k++) {
            const float x = (float)(i % 8 * 8) + (k & 1 ? 5.75f : 2.5f);
            const float y = (float)(i / 8 * 8) + (k & 2 ? 5.75f : 2.5f);
            ip_vert(0, 0, 0xFFFFFFFFu, (x / 128 - 1) * w, (y / 128 - 1) * w, w);
        }
        ip_prim(4u, i * 4);
    }
    ip_run();
    for (unsigned i = 0; i < 64; i++) {
        const unsigned w = 2 * i + 3, at = (i / 8 * 8 + 2) * 512 + i % 8 * 8 + 2;
        int stays = 0;
        for (unsigned j = 0; j < sizeof lit / sizeof lit[0]; j++) stays |= w == lit[j];
        char what[32];
        snprintf(what, sizeof what, "pc w=%u", w);
        const uint32_t edge = stays ? 0xFFFFFFu : 0u;
        expect((fb[at] & 0xFFFFFFu) == edge && (fb[at + 1] & 0xFFFFFFu) == edge &&
               (fb[at + 512] & 0xFFFFFFu) == edge && (fb[at + 513] & 0xFFFFFFu) == 0xFFFFFFu,
               "reciprocal", what);
    }
}
static void test_ge_interpolation_psp(void) {
    static const float width[6] = { 256.0f, 255.0f, 100.0f, 37.0f, 200.5f, 3.0f };
    static const uint64_t ramp[6] = { 0xF9312851805E1B25ull, 0xC6B109AA08F0F028ull, 0xB2306E04521D759Dull,
                                      0x22FB0CCA36AE4926ull, 0x0A156132D6CB114Bull, 0x8AB8269A13F8A762ull };
    const uint32_t left = 0xFF14FF00u, right = 0xFF2800FFu;
    char what[32];
    ip_begin();
    for (uint32_t i = 0; i < 6u; i++) {
        const uint32_t first = s_ip_n;
        const float x = i == 4u ? 0.5f : 0.0f, y = (float)(2u * i);
        ip_vert(0, 0, left, x, y, 0); ip_vert(0, 0, right, width[i], y, 0);
        ip_vert(0, 0, left, x, y + 1.0f, 0); ip_vert(0, 0, right, width[i], y + 1.0f, 0);
        ip_prim(4u, first);
    }
    const uint32_t lines = s_ip_n;
    ip_vert(0, 0, left, 0.0f, 12.5f, 0); ip_vert(0, 0, right, 200.0f, 12.5f, 0);
    ip_vert(0, 0, left, 0.0f, 13.5f, 0); ip_vert(0, 0, right, 37.0f, 13.5f, 0);
    ip_prim(1u, lines);
    ip_run();
    for (uint32_t i = 0; i < 6u; i++) {
        snprintf(what, sizeof what, "a ramp %.1f wide", (double)width[i]);
        ip_check(what, 256u, 2u * i, 2u * i + 1u, ramp[i]);
    }
    ip_check("a line 200 long", 256u, 12u, 13u, 0x84BABF3436BFAD65ull);
    ip_check("a line 37 long", 256u, 13u, 14u, 0x22FB0CCA36AE4926ull);

    for (uint32_t i = 0; i < 2u; i++) {
        static const float x[3] = { 3.25f, 60.75f, 20.0f }, y[3] = { 2.5f, 20.0f, 62.125f };
        static const uint32_t colour[3] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u };
        ip_begin();
        for (uint32_t k = 0; k < 3u; k++) { const uint32_t v = i ? 2u - k : k; ip_vert(0, 0, colour[v], x[v], y[v], 0); }
        ip_prim(3u, 0u);
        ip_run();
        ip_check(i ? "a triangle, wound the other way" : "a triangle", 64u, 0u, 64u, 0x31EA6E41305DFBFFull);
    }

    ip_begin();
    ip_transform();
    ip_vert(0, 0, left, -1.0f, -1.0f, 1.0f); ip_vert(0, 0, right, 4.0f, -4.0f, 4.0f);
    ip_vert(0, 0, left, -1.0f, -0.984375f, 1.0f); ip_vert(0, 0, right, 4.0f, -3.9375f, 4.0f);
    ip_prim(4u, 0u);
    ip_run();
    ip_check("a ramp whose w goes from 1 to 4", 256u, 0u, 1u, ramp[0]);

    /* persp0 and persp1 are PSP digests. The other eleven are model digests from #5832's
     * measured rules and the PSP-GE-EXACT-007 inputs in gx_run. The raw pictures are private. */
    static const struct { const char *name; float w[4], u0, u1, v0, v1; uint64_t digest; } cells[] = {
        { "persp0", { 1, 4, 1, 4 }, 0, 1, 0, 1, 0xB36C2F585C8535A5ull },
        { "persp1", { 1, 2.5f, 3, 1.25f }, 0, 1, 0, 1, 0x70F0F623E6BFDD08ull },
        { "pw-16", { 1, 16, 11, 5 }, 0, 1, 0, 1, 0xE5918766E87B4A2Dull },
        { "pw-64", { 1, 64, 37, 11 }, 0, 1, 0, 1, 0xDF7473D0A02A59A5ull },
        { "pw-1000", { 1, 1000, 701, 83 }, 0, 1, 0, 1, 0x07B877DEA9CE5E96ull },
        { "pw-floor", { 30, 30, 1, 1 }, 0, 1, 0, 1, 0xA22DC1CF8AAE77D1ull },
        { "pw-near", { 0.015625f, 0.0390625f, 0.046875f, 0.01953125f }, 0, 1, 0, 1, 0x70F0F623E6BFDD08ull },
        { "pu-neg", { 1, 2.5f, 3, 1.25f }, -1, 1, -0.75f, 0.5f, 0xE10998D7C0393642ull },
        { "pu-8", { 1, 2.5f, 3, 1.25f }, 0, 8, 0, 3, 0x642C21113124BFF6ull },
        { "pu-100", { 1, 2.5f, 3, 1.25f }, 100, 101, 0, 100, 0xDAD584EC9BC2BEF3ull },
        { "pu-narrow", { 1, 2.5f, 3, 1.25f }, 5.25f, 5.75f, 0.5f, 0.75f, 0x8B9E25896DA83DD2ull },
        { "pa-1", { 1, 1, 1, 1 }, 0, 0.7f, 0.1f, 0.9f, 0x54AA9A9243427E25ull },
        { "pa-3", { 3, 3, 3, 3 }, 0, 0.7f, 0.1f, 0.9f, 0x19C20E8582C7D825ull },
    };
    uint32_t *tex = (uint32_t *)SR_HOST(IP_TEX);
    for (uint32_t i = 0; i < 256u * 256u; i++) tex[i] = 0xFF000000u | i;     /* red and green name the texel */
    for (uint32_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        ip_begin();
        W(0x1E, 1u); W(0xC0, 0u); W(0xC2, 0u); W(0xC3, 3u); W(0xA0, IP_TEX & 0x00FFFFFFu);
        W(0xA8, ((IP_TEX >> 8) & 0x000F0000u) | 256u); W(0xB8, 8u | (8u << 8)); W(0xC6, 0u); W(0xC7, i < 2 ? 0x101u : 0u); W(0xC8, 0u);
        W(0xC9, 0x103u); W(0xCB, 0u); W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, 0u); W(0x4B, 0u); W(0x50, 0u);
        ip_transform();
        for (uint32_t k = 0; k < 4u; k++) {
            const float z = cells[i].w[k], x = k & 1u ? 64.0f : 0.0f, y = k & 2u ? 64.0f : 0.0f;
            ip_vert(k & 1u ? cells[i].u1 : cells[i].u0, k & 2u ? cells[i].v1 : cells[i].v0,
                    0xFFFFFFFFu, (x / 128 - 1) * z, (y / 128 - 1) * z, z);
        }
        ip_prim(4u, 0u);
        ip_run();
        ip_check(cells[i].name, 64u, 0u, 64u, cells[i].digest);
    }
}

/* Synthetic checks of case 289 (ge_shared.h GePlane says how far it is measured). At equal w the largest absolute u
 * leaves just whole texels in the 15-bit plane. Through mode skips the plane, but
 * both paths cut towards zero to sixteenths before rounding down. */
static void test_ge_interpolation_outside(void) {
    GeVtx a = { .rw = 1.0f }, b = { .rw = 1.0f / 1000.0f }, c = { .rw = 1.0f };
    expect(ge_uvq_measured(&a, &b, &c, 256, 256), "interpolation_outside", "w from 1 to 1000");
    const GeVtx tiny = { .rw = 0x1p-102f };
    expect(!ge_uvq_measured(&tiny, &tiny, &tiny, 256, 256), "interpolation_outside", "1/w below the plane's range");
    b.rw = 0.0005f;
    expect(!ge_uvq_measured(&a, &b, &c, 256, 256), "interpolation_outside", "unmeasured w ratio");
    b.rw = 1.0f; b.u = -25600.0f; b.v = 25600.0f;
    expect(ge_uvq_measured(&a, &b, &c, 256, 256), "interpolation_outside", "100 textures in either direction");
    /* The pu-100 row spans u = 100 to 101. */
    b.u = 101.0f * 256.0f;
    expect(ge_uvq_measured(&a, &b, &c, 256, 256), "interpolation_outside", "far edge of pu-100");
    b.u += 1.0f;
    expect(!ge_uvq_measured(&a, &b, &c, 256, 256), "interpolation_outside", "beyond pu-100");
    const GeTriGrid grid = ge_tri_grid(300, 10, 500, 400, 20, 200, 147200);
    expect(grid.first == 1, "interpolation_outside", "start opposite the middle corner on the left");
    uint32_t *tex = (uint32_t *)SR_HOST(IP_TEX);
    const uint32_t *fb = (const uint32_t *)SR_HOST(0x04100000u);
    for (uint32_t i = 0; i < 256u * 256u; i++) tex[i] = 0xFF000000u | i;     /* red and green name the texel */
    for (int through = 0; through < 2; through++) {
        ip_begin();
        W(0x1E, 1u); W(0xC0, 0u); W(0xC2, 0u); W(0xC3, 3u); W(0xA0, IP_TEX & 0x00FFFFFFu);
        W(0xA8, ((IP_TEX >> 8) & 0x000F0000u) | 256u); W(0xB8, 8u | (8u << 8)); W(0xC6, 0u); W(0xC7, 0u); W(0xC8, 0u);
        W(0xC9, 0x103u); W(0xCB, 0u); W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, 0u); W(0x4B, 0u); W(0x50, 0u);
        if (!through) ip_transform();
        for (int k = 0; k < 3; k++) {
            const float x = k == 1 ? 64.0f : 0.0f, y = k == 2 ? 64.0f : 0.0f;
            if (through) ip_vert(-0.03125f, -1.0625f, 0xFFFFFFFFu, x, y, 0);
            else ip_vert(-25344.75f / 256, -1.03125f / 256, 0xFFFFFFFFu, x / 128 - 1, y / 128 - 1, 1);
        }
        ip_prim(3u, 0u);
        ip_run();
        unsigned wrong = 0;
        for (int y = 0; y < 63; y++)
            for (int x = 0; x + y < 63; x++)
                wrong += (fb[y * 512 + x] & 0xFFFFFFu) != (through ? 0xFE00u : 0xFF00u);
        expect(!wrong, "interpolation_outside", through ? "negative through coordinates" : "negative equal-w plane");
    }
}

/* What a PSP shows along a line (PSP-GE-LINE-001, #3284; PSP-3000, system software 6.61, boots 684 and 686, the same in
 * every word): the program's own lists, 7,392 pixels to a cell, in 12 directions, 5, 16, 33 and 200 pixels long, from either
 * end, with the ends on pixel centres and a sixteenth of a pixel beside them. ge_line in ge_shared.h holds the rule.
 *   z   depth, 1000 to 60000 in through mode;
 *   tn  nearest, 45/64 of a texel to a pixel in u and 19/64 in v; to one texel to a pixel, u up and v down, so that
 *       every centre lies between two texels; su, sv tn smooth; lv two mip levels;
 *   co  smooth colour; fo fog; an, as antialiased on tn and su; ac an antialiased line's alpha.
 * Each texel names its column and row; w1, w2 and w14 are transform mode with w 1, with w 2, and with w from 1 to 4. */
enum { LINE_Z, LINE_TN, LINE_TO, LINE_SU, LINE_SV, LINE_LV, LINE_CO, LINE_FO, LINE_AN, LINE_AS, LINE_AC };
enum { LINE_THRU, LINE_W1, LINE_W2, LINE_W14 };
#define LINE_NONE 0xFFFFFFFFu
static uint32_t s_line_head[3], s_line_px[3][201];

/* One list: the lines of 5, 16 and 33 pixels (`k` 0 to 3) or the one of 200 (4, 5) in direction `d`. Bit 0 of k: the
 * ends beside the centres; from k's 2, and for 5, from the other end. Fills s_line_px with a word for each place along
 * the longer axis, the other axis on top and below it what the pixel shows, and s_line_head as the program did. */
static void line_list(int what, int how, unsigned d, unsigned k) {
    /* the other axis for each pixel of the longer one, in 1/512; directions 4 to 8 run along y */
    static const int slope[12] = { 0, 137, 296, 512, 296, 137, 0, -137, -296, -512, -296, -137 };
    static const unsigned lengths[3] = { 5, 16, 33 };
    const unsigned lines = k < 4 ? 3 : 1, back = k < 4 ? k >> 1 : k & 1, tall = d >= 4 && d <= 8, smooth = what == LINE_SU || what == LINE_SV || what == LINE_AS;
    const int depth = what == LINE_Z || what == LINE_AC, aa = what >= LINE_AN;
    unsigned low[3], length[3];
    ip_begin();
    W(0x9E, 0x180000u); W(0x9F, 512u);
    if (depth) {                                     /* an empty depth buffer, for the pixels with alpha 0 */
        W(0xD3, 0x401u); ip_vert(0, 0, 0, 0, 0, 0); ip_vert(0, 0, 0, 256, 256, 0); ip_prim(6u, 0u);
        W(0xD3, 0u); W(0x23, 1u); W(0xDE, 1u); W(0xE7, 0u);
    }
    const uint32_t tex = IP_TEX + (what == LINE_SV ? 0x4000u : what == LINE_LV ? 0x8000u : 0u), half = IP_TEX + 0xC000u;
    W(0x50, what == LINE_CO);
    W(0x1E, what != LINE_Z && what != LINE_CO && what != LINE_FO && what != LINE_AC);
    W(0xC0, 0u); W(0xC2, what == LINE_LV ? 1u << 16 : 0u); W(0xC3, 3u); W(0xC6, smooth ? 0x101u : what == LINE_LV ? 6u : 0u);
    W(0xA0, tex & 0xFFFFFFu); W(0xA8, (tex >> 8 & 0x0F0000u) | 64u); W(0xB8, 0x0606u);
    W(0xA1, half & 0xFFFFFFu); W(0xA9, (half >> 8 & 0x0F0000u) | 32u); W(0xB9, 0x0505u);
    W(0xC7, 0u); W(0xC8, 0u); W(0xC9, 0x103u); W(0xCB, 0u); W(0x48, f24(1)); W(0x49, f24(1)); W(0x4A, 0u); W(0x4B, 0u);
    if (how != LINE_THRU) {
        const int wz = how >= LINE_W2, z = what == LINE_Z;
        float proj[16] = { [0] = 1, [5] = 1 };
        proj[wz ? 11 : 15] = 1;
        if (z) { proj[10] = wz ? 1.25f : 1; proj[14] = wz ? -1.25f : 0; }
        ip_transform();
        wide_matrix(0x3E, proj, 16);
        W(0x44, z ? f24(20000) : 0u);
    }
    if (what == LINE_FO) { W(0x1F, 1u); W(0xCF, 0xFF0000u); W(0xCD, how == LINE_W14 ? f24(-0.875f) : 0u); W(0xCE, f24(how == LINE_W14 ? 0.3f : 1)); }
    W(0x25, aa);
    if (what == LINE_AC) { W(0x21, 1u); W(0xDF, 0xA2u); W(0xE1, 0u); }      /* source times its alpha */
    const uint32_t first = s_ip_n;
    for (unsigned n = 0; n < lines; n++) {
        const unsigned at = k < 4 ? 8 : 20, left = k < 4 ? 64 * n : 0;
        const int size = abs(slope[d]), rise = ((int)(length[n] = k < 4 ? lengths[n] : 200) * size + 256) >> 9;
        const float beside = k & 1 && k < 4 ? 0.0625f : k == 5 ? 0.0625f : 0;
        const float ahead = (float)at + 0.5f + beside, from = (float)at + 0.5f - beside + (float)(slope[d] < 0 ? rise : 0);
        low[n] = at + (tall ? 0 : left);
        for (unsigned i = 0; i < 2; i++) {
            const unsigned e = i ^ back;
            const float len = (float)length[n], w = how == LINE_W14 && e ? 4 : how == LINE_W2 ? 2 : 1;
            const float major = ahead + (e ? len : 0), minor = from + (float)(e ? slope[d] < 0 ? -rise : rise : 0);
            const float x = (float)left + (tall ? minor : major), y = tall ? major : minor;
            const float du = what == LINE_TO ? 1 : what == LINE_LV ? 1.25f : 0.703125f, dv = what == LINE_TO ? -1 : what == LINE_LV ? 0.75f : 0.296875f;
            const float u = (what == LINE_TO ? 0 : 3.25f) + (e ? len * du : 0), v = (what == LINE_TO ? len : 5.5f) + (e ? len * dv : 0);
            const uint32_t colour = what != LINE_CO ? 0xFFFFFFFFu : e ? 0xFF2800FFu : 0xFF14FF00u;
            if (how == LINE_THRU) ip_vert(u, v, colour, x, y, what != LINE_Z ? 1 : e ? 60000 : 1000);
            else ip_vert(u / 64, v / 64, colour, (x / 128 - 1) * w, (y / 128 - 1) * w, how != LINE_W1 ? w : e ? 0.95f : 0.05f);
        }
    }
    ip_prim(1u, first);
    ip_run();
    const uint32_t *fb = (const uint32_t *)SR_HOST(0x04100000u);
    const uint16_t *z = depth ? ge_zbuf_ptr() : NULL;
    unsigned drawn[3] = { 0 }, shared[3] = { 0 }, outside = 0;
    memset(s_line_px, 0xFF, sizeof s_line_px);
    for (unsigned y = 0; y < (k < 4 ? 64 : 256); y++)
        for (unsigned x = 0; x < 256; x++) {
            const uint32_t c = fb[y * 512 + x] & 0xFFFFFFu, stored = z ? z[y * 512 + x] : 0;
            const unsigned n = k < 4 ? x >> 6 : 0, along = tall ? y : x;
            if (!(c | stored)) continue;
            if (n >= lines || along < low[n] || along - low[n] > length[n]) { outside++; continue; }
            uint32_t *px = &s_line_px[n][along - low[n]];
            drawn[n]++;
            if (*px != LINE_NONE) { shared[n]++; continue; }
            *px = (tall ? x : y) << 24 | (what == LINE_Z ? (c ? 0x10000u : 0) | stored : c);
        }
    for (unsigned n = 0; n < lines; n++)
        s_line_head[n] = low[n] | drawn[n] << 8 | (shared[n] < 15 ? shared[n] : 15) << 16 | (outside < 15 ? outside : 15) << 20 | d << 24 | tall << 28;
}

static void test_ge_line_values(void) {
    /* The checksums the PSP's program wrote after each cell. */
    static const struct { const char *name; uint8_t what, how; uint32_t sum; } cells[] = {
        { "z-thru", LINE_Z, LINE_THRU, 0xAFCC15FDu }, { "z-w1", LINE_Z, LINE_W1, 0xDF1F3727u },
        { "z-w14", LINE_Z, LINE_W14, 0xB287331Fu }, { "z-w2", LINE_Z, LINE_W2, 0xB314D025u },
        { "tn-thru", LINE_TN, LINE_THRU, 0xE26FBE71u }, { "tn-w1", LINE_TN, LINE_W1, 0xE26FBE71u },
        { "tn-w14", LINE_TN, LINE_W14, 0x6FFA9A41u }, { "tn-w2", LINE_TN, LINE_W2, 0xE26FBE71u },
        { "to-thru", LINE_TO, LINE_THRU, 0x2CBB9A05u }, { "to-w1", LINE_TO, LINE_W1, 0x2CBB9A05u },
        { "to-w14", LINE_TO, LINE_W14, 0x1839BD75u },
        { "su-thru", LINE_SU, LINE_THRU, 0xAC3A8986u }, { "su-w1", LINE_SU, LINE_W1, 0xAC3A8986u },
        { "su-w14", LINE_SU, LINE_W14, 0xB1A516B6u },
        { "sv-thru", LINE_SV, LINE_THRU, 0x97E68986u }, { "sv-w1", LINE_SV, LINE_W1, 0x97E68986u },
        { "sv-w14", LINE_SV, LINE_W14, 0xC83416B6u },
        { "lv-thru", LINE_LV, LINE_THRU, 0x85C58B11u }, { "lv-w1", LINE_LV, LINE_W1, 0x85C58B11u },
        { "lv-w14", LINE_LV, LINE_W14, 0xB87CAF1Fu },
        { "co-thru", LINE_CO, LINE_THRU, 0x7240E608u }, { "co-w1", LINE_CO, LINE_W1, 0x7240E608u },
        { "co-w14", LINE_CO, LINE_W14, 0x7240E608u },
        { "fo-w1", LINE_FO, LINE_W1, 0x1D710050u }, { "fo-w14", LINE_FO, LINE_W14, 0xFF301C19u },
        { "an-thru", LINE_AN, LINE_THRU, 0x9D367095u }, { "an-w1", LINE_AN, LINE_W1, 0x9D367095u },
        { "an-w14", LINE_AN, LINE_W14, 0x9D367095u }, { "as-thru", LINE_AS, LINE_THRU, 0x2B3092CAu },
        { "ac-thru", LINE_AC, LINE_THRU, 0xAB16E473u }, { "ac-w14", LINE_AC, LINE_W14, 0xAB16E473u },
    };
    uint32_t *tex = (uint32_t *)SR_HOST(IP_TEX);
    for (uint32_t i = 0; i < 4096u; i++) {
        const uint32_t x = i & 63u, y = i >> 6, c = (4u * x + 1u) | (4u * y + 2u) << 8 | 0xFF000000u;
        tex[i] = c | (x & 1u ? 0xFF0000u : 0u);
        tex[4096u + i] = c | (y & 1u ? 0xFF0000u : 0u);
        tex[8192u + i] = c;
        if (i < 1024u) tex[12288u + i] = (8u * (i & 31u) + 1u) | (8u * (i >> 5) + 2u) << 8 | 0xFFFF0000u;
    }

    /* Some of the lines, in numbers computed from the rule: the red, green and blue of a pixel, or its depth. */
    static const struct { const char *name; uint8_t what, d, k, n; uint32_t px[6]; } rows[] = {
        /* u runs 0, 0, 1, 2, 3 and v 5, 4, 3, 2, 1: each step falls short of a texel, seen from the line's start */
        { "a texel to a pixel, 5 long", LINE_TO, 0, 0, 0, { 0x1601, 0x1201, 0xFF0E05, 0x0A09, 0xFF060D, LINE_NONE } },
        /* 16 is a power of two, so the steps are exact: u 0, 1, 2 and v 16, 15, 14 */
        { "a texel to a pixel, 16 long", LINE_TO, 0, 0, 1, { 0x4201, 0xFF3E05, 0x3A09, 0xFF360D, 0x3211, 0xFF2E15 } },
        /* at 45 degrees with the ends at (8.5625, 8.4375) and (13.5625, 13.4375): a sixteenth further along y, not x */
        { "the colour at 45 degrees", LINE_CO, 3, 1, 0, { 0x14FB03, 0x18C836, 0x1C9569, 0x20629C, 0x242FCF, LINE_NONE } },
        { "a depth of 12800", LINE_Z, 0, 0, 0, { 1000, 12799, 24599, 36399, 48199, LINE_NONE } },
        /* antialiased from (72.5, 8.5) through the centres: one pixel to the left, (71, 8) and (72, 9), an eighth of it a texel */
        { "an antialiased line at 45 degrees", LINE_AN, 3, 0, 1, { 0x0621, 0xFF0625, 0xFF0625, 0xFF0625, 0xFF0625, 0xFF0625 } },
    };
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        char text[160];
        int ok = 1;
        line_list(rows[i].what, LINE_THRU, rows[i].d, rows[i].k);
        for (unsigned p = 0; p < 6 && ok; p++) {
            const uint32_t c = s_line_px[rows[i].n][p], got = c == LINE_NONE ? c : c & (rows[i].what == LINE_Z ? 0xFFFFu : 0xFFFFFFu);
            ok = got == rows[i].px[p];
            snprintf(text, sizeof text, "%s: pixel %u shows %06x, a PSP's %06x", rows[i].name, p, got, rows[i].px[p]);
        }
        expect(ok, "line_values", text);
    }

    /* Our choice, not measured: a centre a sixteenth before a vertex at the range's end keeps that depth and is drawn. */
    ip_begin();
    ip_transform();
    W(0x44, f24(32767)); W(0x1E, 0u);
    ip_vert(0, 0, 0xFFFFFFFFu, 8.5625f / 128 - 1, 8.5f / 128 - 1, 1);
    ip_vert(0, 0, 0xFFFFFFFFu, 16.5625f / 128 - 1, 8.5f / 128 - 1, -1);
    {
        float proj[16] = { [0] = 1, [5] = 1, [10] = 1, [15] = 1 };
        wide_matrix(0x3E, proj, 16);
    }
    ip_prim(1u, 0u);
    ip_run();
    expect(*(const uint32_t *)SR_HOST(0x04100000u + (8u * 512u + 8u) * 4u) != 0u, "line_values", "the first pixel left the depth range");

    for (unsigned c = 0; c < sizeof cells / sizeof cells[0]; c++) {
        uint32_t sum = 2166136261u;
        for (unsigned d = 0; d < 12; d++)
            for (unsigned k = 0; k < 6; k++) {
                line_list(cells[c].what, cells[c].how, d, k);
                static const unsigned length[3] = { 5, 16, 33 };
                unsigned words = 0;
                for (unsigned n = 0; n < (k < 4 ? 3u : 1u); n++) {
                    const unsigned count = (k < 4 ? length[n] : 200u) + 1;
                    sum = (sum ^ s_line_head[n]) * 16777619u;
                    for (unsigned p = 0; p < count; p++) sum = (sum ^ s_line_px[n][p]) * 16777619u;
                    words += 1 + count;
                }
                for (; words < (k < 4 ? 64u : 204u); words++) sum = (sum ^ LINE_NONE) * 16777619u;
            }
        char text[96];
        snprintf(text, sizeof text, "%s: checksum %08" PRIx32 ", a PSP's %08" PRIx32, cells[c].name, sum, cells[c].sum);
        expect(sum == cells[c].sum, "line_values", text);
    }
    memset(tex, 0, 13312u * 4u);
}

/* An RGB-only clear (#3492) that touches the screen's left edge, 32 pixels wide and 16 rows
 * high, is written in place on the frame, and its wing pass draws only the left wing: canvas
 * columns 0 to WIDE_D - 1 take its colour and keep their alpha, and guest VRAM must equal what
 * Fill off leaves, beyond the sprite's 32 columns too. */
/* The counted texture cache (SR_GPU_STATS=2; ge.c's texcache_*) against PSP-GE-TEXCACHE-001's cells, a PSP-3000's answers:
 * a page is read, its texels are written anew, one thing or nothing is done, and it is read again in another list. A cell
 * whose second read showed an old texel on the PSP must count one, and any other none. */
#define TXC_TEX 0x08700000u
#define TXC_OTHER 0x08740000u
#define TXC_VTEX 0x04124000u
static void txc_sprite(uint32_t u, uint32_t v, uint32_t w, uint32_t h, uint32_t y) {
    const float f[10] = { (float)u, (float)v, 0.0f, (float)y, 0.0f, (float)(u + w), (float)(v + h), (float)w, (float)(y + h), 0.0f };
    memcpy(SR_HOST(s_wide_vc), f, sizeof f);
    W(0x1E, 1u); W(0x12, 0x00800183u); W(0x10, (s_wide_vc >> 8) & 0x000F0000u);
    W(0x01, s_wide_vc & 0x00FFFFFFu); W(0x04, (6u << 16) | 2u);
    s_wide_vc += (uint32_t)sizeof f;
}
static void txc_flat(uint32_t w, uint32_t h) {
    const uint32_t at = s_wide_vc;
    wide_vtx(0xFF00C000u, 0.0f, 0.0f);
    wide_vtx(0xFF00C000u, (float)w, (float)h);
    W(0x1E, 0u); W(0x12, (7u << 2) | (3u << 7) | (1u << 23)); W(0x10, (at >> 8) & 0x000F0000u);
    W(0x01, at & 0x00FFFFFFu); W(0x04, (6u << 16) | 2u);
}
static void txc_bind(uint32_t at, uint32_t w, uint32_t h, uint32_t bufw, uint32_t fmt) {
    uint32_t lw = 0, lh = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    W(0xA0, at & 0x00FFFFFFu); W(0xA8, ((at >> 8) & 0x000F0000u) | bufw); W(0xB8, lh << 8 | lw); W(0xC3, fmt);
}
static void txc_target(uint32_t at, uint32_t stride) {
    W(0x9C, at & 0x00FFFFFFu); W(0x9D, stride); W(0xD2, 3u);
}
static void txc_run(void) {
    W(0x0F, 0u); W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, "texcache_counts", "a list did not reach END");
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
}
static void test_ge_texcache_counts(void) {
    enum { BARE, FLUSH, SYNC, ADDR, OTHERS };
    enum { STORE, WORD, DRAWN, COPIED };
    static const struct { const char *name; uint8_t vram, how, x, kib, t8, one, cold; uint16_t w, h; uint8_t old; } cell[] = {
        { "ram-next-bare", 0, STORE, BARE, 0, 0, 0, 0, 32, 32, 1 }, { "ram-next-flush", 0, STORE, FLUSH, 0, 0, 0, 0, 32, 32, 0 },
        { "ram-next-sync", 0, STORE, SYNC, 0, 0, 0, 0, 32, 32, 1 }, { "ram-next-addr", 0, STORE, ADDR, 0, 0, 0, 0, 32, 32, 1 },
        { "ram-next-o1", 0, STORE, OTHERS, 1, 0, 0, 0, 32, 32, 1 }, { "ram-next-o8", 0, STORE, OTHERS, 8, 0, 0, 0, 32, 32, 1 },
        { "ram-next-o16", 0, STORE, OTHERS, 16, 0, 0, 0, 32, 32, 0 }, { "k1-o8", 0, STORE, OTHERS, 8, 0, 0, 0, 16, 16, 1 },
        { "k1-o16", 0, STORE, OTHERS, 16, 0, 0, 0, 16, 16, 0 }, { "big-ram-next-bare", 0, STORE, BARE, 0, 0, 0, 0, 128, 64, 0 },
        { "line-one", 0, STORE, BARE, 0, 0, 1, 0, 32, 32, 1 }, { "t8-next-bare", 0, STORE, BARE, 0, 1, 0, 0, 32, 32, 1 },
        { "t8-next-flush", 0, STORE, FLUSH, 0, 1, 0, 0, 32, 32, 0 },
        { "vram-next-bare", 1, STORE, BARE, 0, 0, 0, 0, 32, 32, 1 }, { "vram-next-flush", 1, STORE, FLUSH, 0, 0, 0, 0, 32, 32, 0 },
        { "vram-word", 1, WORD, BARE, 0, 0, 0, 0, 32, 32, 1 },
        { "vram-next-o16", 1, STORE, OTHERS, 16, 0, 0, 0, 32, 32, 0 },
        { "rtt-next-bare", 1, DRAWN, BARE, 0, 0, 0, 0, 32, 16, 1 }, { "rtt-next-flush", 1, DRAWN, FLUSH, 0, 0, 0, 0, 32, 16, 0 },
        { "over-cold-next-bare", 1, DRAWN, BARE, 0, 0, 0, 1, 32, 16, 0 },
        { "xfer-next-bare", 1, COPIED, BARE, 0, 0, 0, 0, 32, 16, 1 }, { "xfer-next-flush", 1, COPIED, FLUSH, 0, 0, 0, 0, 32, 16, 0 },
    };
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
    for (size_t i = 0; i < sizeof cell / sizeof cell[0]; i++) {
        const uint32_t at = cell[i].vram ? TXC_VTEX : TXC_TEX, bufw = cell[i].w < 64u && cell[i].vram ? 64u : cell[i].w;
        const uint32_t fmt = cell[i].t8 ? 5u : 3u, bytes = bufw * 64u * 4u;
        GeTexcacheCounts a, b;
        memset(SR_HOST(at), 0x31, bytes);
        ge_texcache_count_enable(1);
        W(0x13, 0u);
        for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);
        W(0xD3, 0u); W(0xD4, 0u); W(0xD5, (255u << 10) | 127u); W(0xC0, 0u); W(0xC2, 0u); W(0xC6, 0u); W(0xC7, 0x101u); W(0xC8, 0u);
        W(0xC9, 0x103u); W(0xE8, 0u); W(0xE9, 0u); W(0xE7, 1u);
        txc_target(0x04100000u, 128u);
        txc_bind(at, cell[i].w, cell[i].h, bufw, fmt);
        W(0xCB, 0u);
        if (!cell[i].cold) txc_sprite(cell[i].one ? 5u : 0u, cell[i].one ? 3u : 0u, cell[i].one ? 1u : cell[i].w, cell[i].one ? 1u : cell[i].h, 0u);
        txc_run();
        if (cell[i].how == WORD) {
            MEM_W32(at, 0x62626262u);
        } else if (cell[i].how == STORE) {
            memset(SR_HOST(at), 0x62, bytes);
            if (cell[i].vram) sr_gpu_vram_dirty(at, bytes);
        } else if (cell[i].how == DRAWN) {
            txc_target(at, 64u);
            txc_flat(64u, 64u);
            txc_target(0x04100000u, 128u);
        } else {
            W(0xB2, TXC_OTHER & 0x00FFFFF0u); W(0xB3, ((TXC_OTHER >> 8) & 0x00FF0000u) | 64u);
            W(0xB4, at & 0x00FFFFF0u); W(0xB5, ((at >> 8) & 0x00FF0000u) | 64u);
            W(0xEB, 0u); W(0xEC, 0u); W(0xEE, 63u | (63u << 10)); W(0xEA, 1u);
        }
        if (cell[i].x == FLUSH) W(0xCB, 0u);
        if (cell[i].x == SYNC) W(0xCC, 0u);
        if (cell[i].x == OTHERS) {
            txc_bind(TXC_OTHER, 32u, 8u * cell[i].kib, 32u, 3u);
            txc_sprite(0u, 0u, 32u, 8u * cell[i].kib, 128u);
        }
        if (cell[i].x == OTHERS || cell[i].x == ADDR) txc_bind(at, cell[i].w, cell[i].h, bufw, fmt);
        ge_texcache_counts(&a);
        txc_sprite(0u, 0u, cell[i].w, cell[i].h, 64u);
        txc_run();
        ge_texcache_counts(&b);
        char what[96];
        const unsigned long long old = (b.old_ram - a.old_ram) + (b.old_vram - a.old_vram);
        snprintf(what, sizeof what, "%s: %llu PRIMs with old texels, a PSP shows %s", cell[i].name, old, cell[i].old ? "some" : "none");
        expect(old == cell[i].old && (cell[i].vram ? b.old_ram == a.old_ram : b.old_vram == a.old_vram), "texcache_counts", what);
    }
    ge_texcache_count_enable(0);
}

/* Bilinear filtering's rounding (#6099): PSP-GE-EXACT-006's eight quad-* pictures. Each of the 256 x 256 pixels mixes four
 * random texels at one of the 256 weight pairs, and the picture's FNV-1a 64 digest, a word a step, must be the PSP's. */
#define BLX_TEX 0x08600000u
static uint32_t blx_hash(uint32_t i) {
    uint32_t x = i * 0x9E3779B9u + 0x165667B1u;
    x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12; x *= 0x297A2D39u;
    return x ^ (x >> 15);
}
static void test_ge_bilinear_psp(void) {
    static const uint64_t psp[8] = { 0x664CCA5F61F375C6ull, 0x628390C4267AE92Bull, 0xB59C228D569836F7ull, 0x14ABE07FE83D34D2ull,
                                     0x4797FF069FC79864ull, 0x1AACDC325101D2CDull, 0x5E1158CA4BB0E3A1ull, 0xC3A2ED0DB8093AE3ull };
    static const uint32_t format[4] = { 3u, 2u, 1u, 0u };
    uint32_t *fb = (uint32_t *)SR_HOST(0x04100000u);
    for (uint32_t k = 0; k < 8u; k++) {
        for (uint32_t i = 0; i < 512u * 256u; i++) {
            const uint32_t t = blx_hash(i + k * 0x100000u);
            fb[i] = 0x3C000000u;
            if (format[k / 2u] == 3u) ((uint32_t *)SR_HOST(BLX_TEX))[i] = t;
            else ((uint16_t *)SR_HOST(BLX_TEX))[i] = (uint16_t)(t >> 16);
        }
        s_pc = LIST_WIDE;
        W(0x13, 0u); W(0x9C, 0x100000u); W(0x9D, 512u); W(0xD2, 3u); W(0xD4, 0u); W(0xD5, (255u << 10) | 255u);
        for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);
        W(0xD3, 0u); W(0xE7, 1u); W(0xE8, 0u); W(0xE9, 0u); W(0x1E, 1u); W(0xC0, 0u); W(0xC2, 0u); W(0xC3, format[k / 2u]);
        W(0xA0, BLX_TEX & 0x00FFFFFFu); W(0xA8, ((BLX_TEX >> 8) & 0x000F0000u) | 512u); W(0xB8, 9u | (8u << 8));
        W(0xC6, 0x101u); W(0xC7, 0x101u); W(0xC8, 0u); W(0xC9, 0x103u); W(0xCB, 0u);
        for (uint32_t i = 0; i < 256u; i++) {
            const float x = (float)(i % 16u * 16u), y = (float)(i / 16u * 16u), wx = (float)(i % 16u) / 16.0f, wy = (float)(i / 16u) / 16.0f;
            const float v[10] = { x + wx, y + wy, x, y, 0.0f, x + 16.0f + wx, y + 16.0f + wy, x + 16.0f, y + 16.0f, 0.0f };
            memcpy(SR_HOST(WIDE_VERTS + i * 40u), v, sizeof v);
        }
        W(0x12, 0x00800183u); W(0x10, (WIDE_VERTS >> 8) & 0x000F0000u); W(0x01, WIDE_VERTS & 0x00FFFFFFu);
        W(0x04, (6u << 16) | 512u); W(0x1E, 0u); W(0x0C, 0u);
        expect(ge_run_list(LIST_WIDE, 0) == 0, "bilinear_psp", "a list did not reach END");
        uint64_t digest = 0xCBF29CE484222325ull;
        for (uint32_t y = 0; y < 256u; y++)
            for (uint32_t x = 0; x < 256u; x++) digest = (digest ^ fb[y * 512u + x]) * 0x100000001B3ull;
        char what[96];
        snprintf(what, sizeof what, "picture %" PRIu32 ": digest %016" PRIx64 ", a PSP's is %016" PRIx64, k, digest, psp[k]);
        expect(digest == psp[k], "bilinear_psp", what);
    }
}

static void test_ge_wide_rgb_clear(void) {
    const char *scenario = "wide_rgb_clear";
    const uint32_t through = (7u << 2) | (3u << 7) | (1u << 23);
    uint8_t *frames[2] = { (uint8_t *)malloc(WIDE_VRAM_SIZE), (uint8_t *)malloc(WIDE_VRAM_SIZE) };
    const int old_twin = ge_twin_mode();
    ge_twin_set_mode(0);
    for (int on = 0; on < 2 && frames[0] && frames[1]; on++) {
        memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
        expect(ge_wide_set_wing(on ? WIDE_D : 0) == (on ? WIDE_D : 0), scenario,
               "the wing width is taken as given");
        ge_wide_note_display(WIDE_FB);
        s_pc = LIST_WIDE;
        s_wide_vc = WIDE_VERTS;
        W(0x10, 0x080000u);
        W(0x13, 0u);
        W(0x9C, WIDE_FB & 0x00FFFFFFu);
        W(0x9D, 512u);
        W(0xD2, 3u);
        W(0xD4, 0u);
        W(0xD5, (271u << 10) | 479u);
        for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
        W(0xE8, 0u);
        W(0xE9, 0u);
        const uint32_t at = s_wide_vc;
        wide_vtx(WIDE_BG, 0.0f, 0.0f);
        wide_vtx(WIDE_BG, 32.0f, 16.0f);
        W(0xD3, 0x101u);                       /* clear colour, keep alpha */
        W(0x12, through);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (6u << 16) | 2u);
        W(0xD3, 0u);
        W(0x0C, 0u);
        expect(ge_run_list(LIST_WIDE, 0) == 0, scenario, "list did not reach END");
        memcpy(frames[on], SR_HOST(WIDE_VRAM), WIDE_VRAM_SIZE);
    }
    if (frames[0] && frames[1]) {
        const uint32_t *frame = (const uint32_t *)frames[0];
        expect(frame[15u * 512u + 31u] == (WIDE_BG & 0x00FFFFFFu) && frame[32u] == 0u &&
               frame[16u * 512u] == 0u, scenario, "the clear did not cover exactly its rectangle");
        const uint32_t *canvas = ge_wide_canvas(WIDE_FB, NULL);
        expect(ge_wide_drawn(WIDE_FB) && canvas &&
               canvas[15u * GE_WIDE_CANVAS_W + WIDE_D - 1u] == (WIDE_BG & 0x00FFFFFFu) &&
               canvas[15u * GE_WIDE_CANVAS_W + WIDE_D] == 0u, scenario,
               "the left wing does not hold the clear");
        expect(memcmp(frames[0], frames[1], WIDE_VRAM_SIZE) == 0, scenario,
               "the wing pass wrote guest VRAM");
    } else {
        expect(0, scenario, "no memory");
    }
    ge_wide_set_wing(0);
    ge_twin_set_mode(old_twin);
    free(frames[0]);
    free(frames[1]);
}

/* The GE clock charges all covered columns, even when two rows share pixels. */
static double wide_raster_sprite_clk(uint32_t fbw, uint32_t x2) {
    const uint32_t through = (7u << 2) | (3u << 7) | (1u << 23);
    memset(SR_HOST(WIDE_VRAM), 0, WIDE_VRAM_SIZE);
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
    W(0x10, 0x080000u);
    W(0x13, 0u);
    W(0x9C, WIDE_FB & 0x00FFFFFFu);
    W(0x9D, fbw);
    W(0xD2, 3u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 511u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | x2);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0x50, 0u);
    const uint32_t at = s_wide_vc;
    wide_vtx(WIDE_BAR, 0.0f, 0.0f);
    wide_vtx(WIDE_BAR, 512.0f, 16.0f);
    W(0x12, through);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | 2u);
    W(0x0F, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, "wide_raster_clk", "list did not reach END");
    return ge_timing_run_clk();
}

static void test_ge_wide_raster_timing(void) {
    ge_wide_set_wing(0);
    ge_timing_set_enabled(1);
    const double wide = wide_raster_sprite_clk(512u, 511u);
    const double screen = wide_raster_sprite_clk(512u, 479u);
    const double narrow = wide_raster_sprite_clk(480u, 511u);
    const double mid = wide_raster_sprite_clk(500u, 511u);
    const double small = wide_raster_sprite_clk(256u, 479u);
    ge_timing_set_enabled(0);
    if (!(screen > 0.0 && wide > screen && narrow == wide && mid == wide && small == screen)) {
        fprintf(stderr, "wide_raster_clk: GE clock %.3f (512 stride, x2 511), %.3f (512 stride, x2 479), "
                        "%.3f (480 stride, x2 511), %.3f (500 stride, x2 511), %.3f (256 stride, x2 479)\n",
                wide, screen, narrow, mid, small);
        expect(0, "wide_raster_clk",
               "only the scissor changes the number of columns charged");
    }
}

/* Raster writes against the buffers' strides (#2193). Column x of row y is guest address
 * (y * stride + x), so a write past the stride lands in the next row, or past the last row.
 * Colour follows PSP-GE-RASTER-002 in docs/HARDWARE_ORACLE.md, including the stencil byte.
 *   depth: a 512-stride target with a 256-wide depth buffer, cleared to depth A over 512x272,
 *     then a depth-writing sprite (ALWAYS, depth B) on rows 0-9 at x 256-511. A depth write past
 *     zbw is word y * zbw + x (PSP-GE-RASTER-004, docs/HARDWARE_ORACLE.md, PSP-3000 2026-11-20):
 *     the sprite's depth lands in rows 1-10 of columns 0-255, and the clear also writes the 256
 *     words past the buffer's last row (256 x 272 + 256 words in all, as the PSP's did).
 *   clear: a depth clear (depth C) under a scissor of x 0-99 must write columns 0-99 only
 *     (PSP-GE-RASTER-004 dc-scissor). */
#define RSB_FB         0x04000000u
#define RSB_ZB         0x04100000u
#define RSB_BG         0x5a5a5a5au
#define RSB_SPRITE     0xff3080c0u
#define RSB_DEPTH_SENT 0x1234u
#define RSB_DEPTH_A    0x4000u
#define RSB_DEPTH_B    0x0100u
#define RSB_DEPTH_C    0x7777u

static void rsb_vtx(uint32_t color, float x, float y, float z) {
    uint8_t *d = (uint8_t *)SR_HOST(s_wide_vc);
    const float pos[3] = { x, y, z };
    memcpy(d, &color, 4);
    memcpy(d + 4, pos, 12);
    s_wide_vc += 16u;
}

static void rsb_sprite(uint32_t color, float x0, float y0, float x1, float y1, float z) {
    const uint32_t at = s_wide_vc;
    rsb_vtx(color, x0, y0, z);
    rsb_vtx(color, x1, y1, z);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | 2u);
}

/* The list's state: an 8888 target at RSB_FB with stride fbw, depth at RSB_ZB with stride
 * zbw, every unit off, depth writes on with the test ALWAYS (enabled per cell), the region the
 * whole 512x272 and the scissor x 0 to scis_x2 on every row. */
static void rsb_begin(uint32_t fbw, uint32_t zbw, uint32_t scis_x2) {
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
    W(0x10, 0x080000u);
    W(0x13, 0u);
    W(0x9C, RSB_FB & 0x00FFFFFFu);
    W(0x9D, fbw | ((RSB_FB & 0xFF000000u) >> 8));
    W(0x9E, RSB_ZB & 0x00FFFFFFu);
    W(0x9F, zbw | ((RSB_ZB & 0xFF000000u) >> 8));
    W(0xD2, 3u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 511u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | scis_x2);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0xE8, 0u);                                                  /* colour and alpha masks open */
    W(0xE9, 0u);
    W(0xD3, 0u);
    W(0xE7, 0u);                                                  /* depth writes on */
    W(0xDE, 1u);                                                  /* depth test ALWAYS */
    W(0x50, 0u);
    W(0x12, (7u << 2) | (3u << 7) | (1u << 23));                  /* 8888, float, through */
}

static void rsb_end(const char *scenario) {
    W(0x0F, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, scenario, "list did not reach END");
}

static uint32_t rsb_fb(uint32_t linear) {
    uint32_t v;
    memcpy(&v, SR_HOST(RSB_FB + linear * 4u), 4);
    return v;
}

/* Guest depth pixel `linear` (y * zbw + x), at the address ge.c's depth surface uses for it. */
static void *rsb_depth(uint32_t linear) {
    return SR_HOST((RSB_ZB + linear * 2u) | 0x00600000u);
}

/* A CPU write of guest depth: ge.c's cached surface over it is stale, as after a guest store. */
static void rsb_fill_depth(uint32_t pixels, uint16_t z) {
    for (uint32_t i = 0; i < pixels; i++) memcpy(rsb_depth(i), &z, 2);
    ge_zbuf_invalidate_guest_span(RSB_ZB, pixels * 2u + 0x2040u);
}

/* The depth the depth cell leaves at word (x, y) of the 256-wide buffer; row 272 is the 256
 * words past its last row. */
static uint16_t rsb_want_stride_depth(uint32_t x, uint32_t y) {
    (void)x;
    return y >= 1u && y <= 10u ? RSB_DEPTH_B : RSB_DEPTH_A;
}

/* The depth the clear cell leaves: C in columns 0-99, the sentinel elsewhere. */
static uint16_t rsb_want_scissored_clear(uint32_t x, uint32_t y) {
    return y < 272u && x < 100u ? RSB_DEPTH_C : RSB_DEPTH_SENT;
}

/* Every word of the buffer and of the row past it holds want(x, y), once ge.c has written its
 * depth surface back to guest memory. */
static void rsb_check_depth(const char *scenario, uint32_t zbw,
                            uint16_t (*want_at)(uint32_t x, uint32_t y)) {
    if (!ge_zbuf_materialize_current()) {
        expect(0, scenario, "the depth surface was not written back to guest memory");
        return;
    }
    for (uint32_t i = 0; i < zbw * 273u; i++) {
        const uint32_t x = i % zbw, y = i / zbw;
        const uint16_t want = want_at(x, y);
        uint16_t got;
        memcpy(&got, rsb_depth(i), 2);
        if (got != want) {
            fprintf(stderr, "%s: depth pixel (%u,%u) of a %u-wide depth buffer is 0x%04x, want 0x%04x\n",
                    scenario, (unsigned)x, (unsigned)y, (unsigned)zbw, got, want);
            expect(0, scenario, y >= 272u ? "a word past the depth buffer's last row is not the measured one"
                                          : "a depth word is not the one the measured index gives");
            return;
        }
    }
}

static void rsb_colour(uint32_t stride, uint32_t x2, uint32_t y, uint32_t rows, uint32_t count) {
    memset(SR_HOST(RSB_FB), 0x5a, stride * 273u * 4u);
    rsb_begin(stride, 512u, x2);
    rsb_sprite(0xff00ff00u, 0, (float)y, 512, (float)(y + rows), 0);
    rsb_end("raster_stride_colour");
    for (uint32_t i = 0; i < stride * 273u; i++) {
        const uint32_t want = i - y * stride < count ? 0x5a00ff00u : RSB_BG;
        if (rsb_fb(i) != want) {
            fprintf(stderr, "raster_stride_colour: stride %u pixel (%u,%u) is %08x, want %08x\n",
                    stride, i % stride, i / stride, rsb_fb(i), want);
            expect(0, "raster_stride_colour", "wrong extent or stencil byte");
            break;
        }
    }
}

static void test_ge_raster_stride_bounds(void) {
    ge_wide_set_wing(0);
    rsb_colour(500, 511, 0, 16, 8012);
    rsb_colour(256, 479, 100, 10, 2784);

    /* One pixel fits past the stride. The next would wrap into the 0x042 mirror. */
    for (int mode = 0; mode < 3; mode++) {
        const uint32_t bytes = mode == 2 ? 2u : 4u;
        const uint32_t base = 0x04200000u - 257u * bytes;
        MEM_W32(0x041ffffcu, RSB_BG);
        MEM_W32(0x04200000u, RSB_BG);
        rsb_begin(256u, 512u, 511u);
        W(0x9C, base & 0x00ffffffu);
        if (mode) W(0xD3, 0x301u);
        if (bytes == 2) W(0xD2, 2u);   /* 4444 */
        rsb_sprite(RSB_SPRITE, 256, 0, 258, 1, 0);
        rsb_end("raster_stride_end");
        const uint32_t want = mode == 2 ? 0xf38c5a5au : mode ? RSB_SPRITE : 0x5a3080c0u;
        expect(MEM_R32(0x041ffffcu) == want, "raster_stride_end", "missing last pixel in VRAM");
        expect(MEM_R32(0x04200000u) == RSB_BG, "raster_stride_end", "colour wrapped past VRAM");
    }

    /* depth: a 512-stride target, a 256-wide depth buffer */
    rsb_fill_depth(256u * 273u, RSB_DEPTH_SENT);
    rsb_begin(512u, 256u, 511u);
    W(0xD3, 1u | (4u << 8));                                      /* clear mode: depth only */
    rsb_sprite(RSB_SPRITE, 0.0f, 0.0f, 512.0f, 272.0f, (float)RSB_DEPTH_A);
    W(0xD3, 0u);
    W(0x23, 1u);                                                  /* depth test on, ALWAYS */
    rsb_sprite(RSB_SPRITE, 256.0f, 0.0f, 512.0f, 10.0f, (float)RSB_DEPTH_B);
    rsb_end("raster_stride_depth");
    rsb_check_depth("raster_stride_depth", 256u, rsb_want_stride_depth);

    /* clear: a depth clear under a 100-column scissor */
    rsb_fill_depth(256u * 273u, RSB_DEPTH_SENT);
    rsb_begin(512u, 256u, 99u);
    W(0xD3, 1u | (4u << 8));
    rsb_sprite(RSB_SPRITE, 0.0f, 0.0f, 512.0f, 272.0f, (float)RSB_DEPTH_C);
    W(0xD3, 0u);
    rsb_end("raster_stride_depth_clear");
    rsb_check_depth("raster_stride_depth_clear", 256u, rsb_want_scissored_clear);
}

/* Where the corners of triangles and sprites go (#5832; the rule is in ge_shared.h). The 48 cells of the
 * probe case ge-corner-grid, PSP-GE-FAMILY-003, with the count of pixels a PSP-3000 lit in each. A cell
 * draws 16 rectangles in a 64x32 window. One edge of rectangle i lies (i - 8) / 64 of a pixel past a
 * pixel's centre, the other three on whole pixels, so the count gives the first i whose pixel by that
 * edge changes, and with it the whole picture. arg: bit 0 through mode, bit 1 sprites, bit 2 the top or
 * bottom edge instead of the left or right one, bit 3 the far side of the viewport's centre (x 32, y 16),
 * bit 4 a negative viewport scale, bits 5 and 6 the centre's x at 1000 or 3000 instead of 2048, bit 7 the
 * right or bottom edge. */
static const struct { uint8_t arg; uint16_t lit; } k_corner_cells[48] = {
    {0u, 242u}, {8u, 248u}, {4u, 356u}, {12u, 368u}, {1u, 248u}, {9u, 248u}, {5u, 368u}, {13u, 368u},
    {2u, 250u}, {10u, 256u}, {6u, 356u}, {14u, 368u}, {3u, 256u}, {11u, 256u}, {7u, 368u}, {15u, 368u},
    {16u, 242u}, {24u, 248u}, {20u, 356u}, {28u, 368u}, {32u, 248u}, {40u, 248u}, {64u, 242u}, {72u, 248u},
    {128u, 206u}, {136u, 200u}, {132u, 156u}, {140u, 144u}, {129u, 200u}, {137u, 200u}, {133u, 144u},
    {141u, 144u}, {130u, 206u}, {138u, 200u}, {134u, 156u}, {142u, 144u}, {131u, 200u}, {139u, 200u},
    {135u, 144u}, {143u, 144u}, {18u, 250u}, {26u, 256u}, {34u, 256u}, {42u, 256u}, {146u, 206u}, {154u, 200u},
    {162u, 200u}, {170u, 200u},
};
#define CORNER_COLOR 0xff4080c0u

/* The rectangle i of a cell, in pixels of the window. */
static void corner_rect(uint32_t arg, uint32_t i, float r[4]) {
    const int down = (arg & 4u) != 0u, high = (arg & 8u) != 0u, end = (arg & 128u) != 0u;
    const float edge = (down ? high ? 20.5f : 4.5f : high ? 44.5f : 12.5f) + ((float)i - 8.0f) / 64.0f;
    const float whole = end ? down ? high ? 18.0f : 2.0f : high ? 38.0f : 6.0f
                            : down ? high ? 26.0f : 10.0f : high ? 52.0f : 20.0f;
    const float from = down ? 4.0f * (float)i : 2.0f * (float)i, to = from + (down ? 4.0f : 2.0f);
    r[0] = down ? from : end ? whole : edge;
    r[1] = down ? end ? whole : edge : from;
    r[2] = down ? to : end ? edge : whole;
    r[3] = down ? end ? edge : whole : to;
}

/* Is pixel (x, y) of the window lit on a PSP? */
static int corner_lit(uint32_t arg, uint32_t lit, uint32_t x, uint32_t y) {
    const int down = (arg & 4u) != 0u, high = (arg & 8u) != 0u, end = (arg & 128u) != 0u;
    const uint32_t i = down ? x / 4u : y / 2u, at = down ? y : x;
    const uint32_t centre = down ? high ? 20u : 4u : high ? 44u : 12u;   /* the pixel by the edge */
    const uint32_t deep = down ? end ? 2u : 5u : end ? 6u : 7u;          /* the pixels beside it */
    const uint32_t wide = down ? 4u : 2u, n = lit / wide - 16u * deep;   /* rectangles that light it */
    if (at == centre) return end ? i >= 16u - n : i < n;
    return end ? at < centre && at + deep >= centre : at > centre && at <= centre + deep;
}

/* A mesh of 10 x 6 quads over x 20..460, y 16..256, its inner points moved by up to a third of a quad and
 * each quad cut along either diagonal, wound either way. Vertex k of triangle t; form 0 through mode, 1
 * transform mode with w 1, 2 with w 1 and 2 in the same triangles (the model z). */
#define MESH_TRIS 120u
#define MESH_FORMS 3
static uint32_t mesh_hash(uint32_t seed, uint32_t i) {
    uint32_t x = seed * 0x9e3779b9u + i * 0x85ebca6bu + 0x165667b1u;
    x ^= x >> 15; x *= 0x2c1b3c6du; x ^= x >> 12; x *= 0x297a2d39u; x ^= x >> 15;
    return x;
}
static void mesh_vertex(uint32_t seed, int form, uint32_t t, uint32_t k, float pos[3]) {
    static const uint8_t cut[2][6] = { { 0, 1, 2, 2, 1, 3 }, { 0, 1, 3, 3, 2, 0 } };
    const uint32_t quad = t / 2u, h = mesh_hash(seed, 1000u + quad);
    if (((h >> (1u + t % 2u)) & 1u) != 0u) k = 2u - k;                  /* the other winding */
    const uint32_t corner = cut[h & 1u][(t % 2u) * 3u + k];
    const uint32_t gx = quad % 10u + (corner & 1u), gy = quad / 10u + (corner >> 1), g = gy * 11u + gx;
    float x = 20.0f + 44.0f * (float)gx, y = 16.0f + 40.0f * (float)gy;
    if (gx > 0u && gx < 10u) x += ((float)(mesh_hash(seed, 2u * g) & 0xffffu) / 32768.0f - 1.0f) * 14.6f;
    if (gy > 0u && gy < 6u) y += ((float)(mesh_hash(seed, 2u * g + 1u) & 0xffffu) / 32768.0f - 1.0f) * 13.3f;
    const float w = form == 2 && (mesh_hash(seed, 500u + g) & 1u) != 0u ? 2.0f : 1.0f;
    pos[0] = form ? (x - 240.0f) / 240.0f * w : x;
    pos[1] = form ? (136.0f - y) / 136.0f * w : y;
    pos[2] = form ? w - 1.0f : 0.0f;
}

/* Transform mode over the rsb_begin target: identity world and view, a projection whose w is 1 plus the
 * model z, and a viewport that puts pixel (0, 0) of the drawing at the target's first. */
static void corner_viewport(float sx, float sy, float cx, float cy, float half_w, float half_h) {
    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float proj[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1 };
    wide_matrix(0x3A, ident43, 12);
    wide_matrix(0x3C, ident43, 12);
    wide_matrix(0x3E, proj, 16);
    W(0x42, f24(sx)); W(0x43, f24(sy)); W(0x44, 0u);
    W(0x45, f24(cx)); W(0x46, f24(cy)); W(0x47, f24(32768.0f));
    W(0x4C, (uint32_t)((cx - half_w) * 16.0f));
    W(0x4D, (uint32_t)((cy - half_h) * 16.0f));
    W(0x12, (7u << 2) | (3u << 7));
}

static void test_ge_corner_cells(void) {
    for (uint32_t c = 0; c < sizeof k_corner_cells / sizeof k_corner_cells[0]; c++) {
        const uint32_t arg = k_corner_cells[c].arg;
        const int through = (arg & 1u) != 0u, sprite = (arg & 2u) != 0u, down = (arg & 4u) != 0u;
        const float neg = (arg & 16u) != 0u ? -1.0f : 1.0f;
        memset(SR_HOST(RSB_FB), 0, 512u * 33u * 4u);
        rsb_begin(512u, 512u, 479u);
        if (!through)
            corner_viewport(down ? 32.0f : 32.0f * neg, down ? 16.0f * neg : 16.0f,
                            (arg & 32u) ? 1000.0f : (arg & 64u) ? 3000.0f : 2048.0f, 2048.0f, 32.0f, 16.0f);
        const uint32_t at = s_wide_vc;
        for (uint32_t i = 0; i < 16u; i++) {
            float q[4];
            corner_rect(arg, i, q);
            for (uint32_t k = 0; k < 4u && !through; k++) {
                q[k] = (k & 1u) ? (q[k] - 16.0f) / 16.0f : (q[k] - 32.0f) / 32.0f;
                if ((int)(k & 1u) == down) q[k] *= neg;
            }
            static const uint8_t corner[8] = { 0, 1, 2, 2, 1, 3, 0, 3 };
            for (uint32_t k = sprite ? 6u : 0u; k < (sprite ? 8u : 6u); k++)
                rsb_vtx(CORNER_COLOR, q[(corner[k] & 1u) * 2u], q[(corner[k] >> 1) * 2u + 1u], 0.0f);
        }
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, sprite ? (6u << 16) | 32u : (3u << 16) | 96u);
        rsb_end("corner_cells");
        uint32_t lit = 0, bad = 0;
        for (uint32_t i = 0; i < 512u * 33u; i++) {
            const uint32_t x = i % 512u, y = i / 512u, on = (rsb_fb(i) & 0x00FFFFFFu) != 0u;
            const int want = x < 64u && y < 32u && corner_lit(arg, k_corner_cells[c].lit, x, y);
            lit += on;
            bad += (int)on != want;
        }
        if (bad || lit != k_corner_cells[c].lit) {
            fprintf(stderr, "corner_cells: cell %u (arg %u): %u pixels lit, %u on a PSP; %u differ\n", (unsigned)c,
                    (unsigned)arg, (unsigned)lit, (unsigned)k_corner_cells[c].lit, (unsigned)bad);
            expect(0, "corner_cells", "an edge lies where a PSP puts it");
        }
    }
}

/* Triangles that share an edge light each pixel along it once: every pixel of the mesh's rectangle is
 * counted by adding 1 to it. */
static void test_ge_corner_mesh(void) {
    for (int form = 0; form < MESH_FORMS; form++)
        for (uint32_t seed = 1; seed <= 12u; seed++) {
            memset(SR_HOST(RSB_FB), 0, 512u * 272u * 4u);
            rsb_begin(512u, 512u, 479u);
            W(0x21, 1u);                             /* add: FIX white times source and destination */
            W(0xDF, 0xAAu);
            W(0xE0, 0xFFFFFFu);
            W(0xE1, 0xFFFFFFu);
            if (form) corner_viewport(240.0f, -136.0f, 2048.0f, 2048.0f, 240.0f, 136.0f);
            const uint32_t at = s_wide_vc;
            for (uint32_t t = 0; t < MESH_TRIS; t++)
                for (uint32_t k = 0; k < 3u; k++) {
                    float pos[3];
                    mesh_vertex(seed, form, t, k, pos);
                    rsb_vtx(0xff010101u, pos[0], pos[1], pos[2]);
                }
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (3u << 16) | (3u * MESH_TRIS));
            rsb_end("corner_mesh");
            uint32_t gaps = 0, twice = 0, outside = 0;
            for (uint32_t i = 0; i < 512u * 272u; i++) {
                const uint32_t x = i % 512u, y = i / 512u, n = rsb_fb(i) & 0xFFu;
                if (x < 20u || x >= 460u || y < 16u || y >= 256u) outside += n != 0u;
                else if (n != 1u) { if (n) twice++; else gaps++; }
            }
            if (gaps || twice || outside) {
                fprintf(stderr, "corner_mesh: form %d seed %u: %u pixels missing, %u drawn twice, %u outside\n", form,
                        (unsigned)seed, (unsigned)gaps, (unsigned)twice, (unsigned)outside);
                expect(0, "corner_mesh", "triangles that share an edge neither overlap nor leave a gap");
            }
        }
}

/* The other ways to the rasterizer take the same rule: a triangle cut by the near plane (its corners keep w 1),
 * and a curved patch, which is this file's choice, not a measurement. The left edge at 12.53 goes to 12.5625 with
 * w 1, past the centre of column 12; rounded down alone it would light that column. */
static void test_ge_corner_routes(void) {
    static const float ident44[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    static const uint8_t corner[6] = { 0, 1, 2, 2, 1, 3 };
    const float left = (12.53f - 32.0f) / 32.0f, right = (52.0f - 32.0f) / 32.0f;
    for (int patch = 0; patch < 3; patch++) {        /* 2: a patch that the near plane cuts at row 16 */
        memset(SR_HOST(RSB_FB), 0, 512u * 33u * 4u);
        rsb_begin(512u, 512u, 479u);
        W(0x1C, 1u);                                 /* the near plane cuts */
        corner_viewport(32.0f, 16.0f, 2048.0f, 2048.0f, 32.0f, 16.0f);
        wide_matrix(0x3E, ident44, 16);
        const uint32_t at = s_wide_vc;
        if (patch) {                                 /* rows 16 to 28 */
            for (int k = 0; k < 16; k++)
                rsb_vtx(CORNER_COLOR, k % 4 == 3 ? right : left + (right - left) * (float)(k % 4) / 3.0f,
                        patch == 1 ? 0.75f * (float)(k / 4) / 3.0f : -0.75f + 0.5f * (float)(k / 4),
                        patch == 1 ? 0.0f : -2.0f + 2.0f * (float)(k / 4) / 3.0f);
            W(0x36, 0x0101u);                        /* one step each way */
            W(0x37, 0u);                             /* as triangles */
            W(0x01, at & 0x00FFFFFFu);
            W(0x05, 0x0404u);
        } else {                                     /* rows 4 to 28, cut at row 16 */
            for (int k = 0; k < 6; k++)
                rsb_vtx(CORNER_COLOR, (corner[k] & 1u) ? right : left, corner[k] >= 2u ? 0.75f : -0.75f,
                        corner[k] >= 2u ? 0.0f : -2.0f);
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (3u << 16) | 6u);
        }
        rsb_end("corner_routes");
        uint32_t bad = 0;
        for (uint32_t i = 0; i < 512u * 33u; i++) {
            const uint32_t x = i % 512u, y = i / 512u;
            bad += ((rsb_fb(i) & 0x00FFFFFFu) != 0u) != (x >= 13u && x < 52u && y >= 16u && y < 28u);
        }
        if (bad) {
            fprintf(stderr, "corner_routes: %s: %u pixels differ\n", !patch ? "near cut" : patch == 1 ? "patch" : "cut patch",
                    (unsigned)bad);
            expect(0, "corner_routes", "a cut triangle and a patch follow the corner rule");
        }
    }
    /* With the position further from the centre than the centre is from 0, its last bit is the one that counts. */
    expect(line_end_grid(1500.03f, 1000.046875f) == 2500.0f, "corner_routes", "the larger operand sets the last bit");
}

/* The texel of a sprite's extra column (unmeasured, so this only pins the choice): the sprite's own line read at
 * the pixel's centre. From 12.5625 with u 1 at one texel per pixel, column x shows texel x - 12. */
static void test_ge_corner_extra_column(void) {
    const uint32_t tex = 0x08150000u;
    for (uint32_t i = 0; i < 16u; i++) {
        const uint32_t texel = 0xff000001u + i;
        memcpy(SR_HOST(tex + 4u * i), &texel, 4);
    }
    memset(SR_HOST(RSB_FB), 0, 512u * 33u * 4u);
    rsb_begin(512u, 512u, 479u);
    W(0x1E, 1u);
    W(0xC2, 0u); W(0xC3, 3u);
    W(0xA0, tex & 0x00FFFFFFu); W(0xA8, ((tex >> 8) & 0x000F0000u) | 16u); W(0xB8, 4u);
    W(0xC6, 0u); W(0xC7, 0x101u); W(0xC8, 0u); W(0xC9, 0x103u); W(0xCB, 0u);
    const float v[2][5] = { { 1.0f, 0.0f, 12.5625f, 4.0f, 0.0f }, { 9.0f, 1.0f, 20.5625f, 8.0f, 0.0f } };
    const uint32_t at = s_wide_vc;
    memcpy(SR_HOST(at), v, sizeof v);
    s_wide_vc += sizeof v;
    W(0x12, 3u | (3u << 7) | (1u << 23));            /* float texture and position, through */
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | 2u);
    rsb_end("corner_extra_column");
    for (uint32_t x = 11u; x < 22u; x++) {
        const uint32_t want = x >= 12u && x < 21u ? x - 11u : 0u, got = rsb_fb(4u * 512u + x) & 0xFFu;
        if (got == want) continue;
        fprintf(stderr, "corner_extra_column: column %u holds %u, want %u\n", (unsigned)x, (unsigned)got,
                (unsigned)want);
        expect(0, "corner_extra_column", "each column shows the texel at its centre");
    }
}

/* Rectangles on whole pixels keep their pixels: in through mode, and through the 480x272 orthographic
 * projection games use, whose float arithmetic puts a corner a hair beside its pixel. */
static void test_ge_corner_whole_pixels(void) {
    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float ortho[16] = { 2.0f / 480.0f, 0, 0, 0, 0, -2.0f / 272.0f, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1 };
    static const int rects[][4] = { { 0, 0, 480, 272 }, { 1, 1, 479, 271 }, { 239, 135, 241, 137 }, { 7, 11, 300, 201 },
                                    { 299, 60, 433, 61 }, { 100, 100, 101, 230 }, { 453, 253, 480, 272 } };
    for (size_t c = 0; c < 4u * (sizeof rects / sizeof rects[0]); c++) {
        const int *q = rects[c / 4u], transform = (c & 1u) != 0u, sprite = (c & 2u) != 0u;
        memset(SR_HOST(RSB_FB), 0, 512u * 272u * 4u);
        rsb_begin(512u, 512u, 479u);
        if (transform) {
            corner_viewport(240.0f, -136.0f, 2048.0f, 2048.0f, 240.0f, 136.0f);
            wide_matrix(0x3A, ident43, 12);
            wide_matrix(0x3E, ortho, 16);
        }
        const uint32_t at = s_wide_vc;
        static const uint8_t corner[8] = { 0, 1, 2, 2, 1, 3, 0, 3 };
        for (uint32_t k = sprite ? 6u : 0u; k < (sprite ? 8u : 6u); k++)
            rsb_vtx(CORNER_COLOR, (float)q[(corner[k] & 1u) * 2u], (float)q[(corner[k] >> 1) * 2u + 1u], 0.0f);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, sprite ? (6u << 16) | 2u : (3u << 16) | 6u);
        rsb_end("corner_whole_pixels");
        uint32_t bad = 0;
        for (int i = 0; i < 512 * 272; i++) {
            const int x = i % 512, y = i / 512;
            const uint32_t want = x >= q[0] && x < q[2] && y >= q[1] && y < q[3];
            bad += ((rsb_fb((uint32_t)i) & 0x00FFFFFFu) != 0u) != want;
        }
        if (bad) {
            fprintf(stderr, "corner_whole_pixels: (%d,%d)-(%d,%d) %s %s: %u pixels differ\n", q[0], q[1], q[2], q[3],
                    transform ? "transform" : "through", sprite ? "sprite" : "triangles", (unsigned)bad);
            expect(0, "corner_whole_pixels", "a rectangle on whole pixels covers exactly those pixels");
        }
    }
}

/* Antialiased lines (ANTIALIASENABLE, 0x25; #3325). The expected values are the published PSP
 * measurements of PSP-GE-AALINE-001 (PSP-3000, system software 6.61; #3325, issuecomment-7266785572),
 * on that comment's lines and textures:
 *   alpha-*        a white untextured line read through the blend (source alpha, destination 0): each
 *                  pixel's coverage alpha 128 - 256 |d|, the measured value; 80 along a line
 *                  0.1875 above the pixel centres; 128 on a 45-degree line through them; the same pixels
 *                  for vertex alpha 255, 64 and 0; no pixel outside the line;
 *   texel-*        the texel point: the pixel's integer coordinate moved one pixel across the line, +1
 *                  above or left of it and -1 below, right of or on it, nearest on a coordinate texture;
 *                  bilinear at that point on a 64-row texture (v = 1.375 texels for row 12 of a line at
 *                  y = 12.3125) and on a 512x512 one (the equal mix of the four texels around it);
 *   replace-*      the texture function after the coverage: REPLACE RGB keeps it, REPLACE RGBA takes the
 *                  texel's 255, MODULATE by an opaque white texel keeps it;
 *   self-texture   the game's state of #3325 on an 8888 target textured from itself (nearest, REPLACE
 *                  RGB, source-alpha blend, alpha test above 0): coverage * neighbour + (1 - coverage) *
 *                  own, truncated, within 2;
 *   off            with the bit off the vertex alpha and the vertex texture coordinate apply;
 *   *-reverse      the steep line drawn from its other end, at rows 7 to 16, which both draws light:
 *                  the measurement found a line drawn both ways gives the same alpha at the pixels
 *                  both draws share (it says so of a shallow line), and the texel rule it fitted to
 *                  every pixel of its textured draws depends only on which side of the line a centre
 *                  lies;
 *   texel-256      nearest on a 256x64 texture, one of the measured shapes: u = (x - sign(d)) * 256 /
 *                  512 and v = y * 64 / 512, truncated;
 *   texel-diagonal the on-the-line rule (-1) at every pixel of long exact 45-degree lines through pixel
 *                  centres, where float32 arithmetic puts some centres a hair to either side. The move
 *                  is along x: a 45-degree line runs along y (PSP-GE-LINE-001, #3284);
 *   texel-on-rise  the same rule on flat lines: a centre on the line counts as right of it, which is above a
 *                  line whose y grows with x (+1) and below one whose y shrinks (-1);
 *   alpha-rounding a distance that is no whole 1/256: the line's step from its first vertex is rounded down.
 * alpha-flat-shading pins a choice of ge.c, not a PSP measurement (flat shading is unmeasured): the
 * coverage replaces the alpha flat shading picks (the second vertex's), as the published rule
 * replaces the vertex alpha outright.
 * Through and transform mode draw the same steep line at the same drawing coordinates; the steep
 * line's last pixel (41, 17) is drawn, as measured, by the diamond-exit rule (#3340, below). Not
 * covered: mip levels, wrap modes, and clear mode, which is unmeasured. test_ge_clear_prims holds
 * ge.c's choice there (the bit off).
 * ge-aa-line-mutants requires these cases to kill each SR_GE_AA_LINE_MUTANT in ge.c. */
#define AAL_FB     0x04000000u   /* 8888, 512 wide, 512 rows (the self-texture case reads all of them) */
#define AAL_ZB     0x04180000u
#define AAL_COORD  0x09000000u   /* 512x512 8888: R = u & 255, G = v & 255, B = u >> 8 | (v >> 8) << 1 */
#define AAL_ROWS   0x09100000u   /* 512x64 8888: B = 32 v + 16, the centre of row v in 1/32 texels */
#define AAL_WHITE  0x09140000u   /* 16x16 8888 opaque white */
#define AAL_NARROW 0x09150000u   /* 256x64 8888: R = u, G = v */
#define AAL_VT     (3u | (7u << 2) | (3u << 7))   /* float texcoord, 8888 colour, float position */

static int s_aal_transform;

static void aal_vtx(uint32_t color, float u, float v, float x, float y) {
    uint8_t *d = (uint8_t *)SR_HOST(s_wide_vc);
    const float uv[2] = { u, v }, pos[3] = { x, y, 0.0f };
    memcpy(d, uv, 8);
    memcpy(d + 8, &color, 4);
    memcpy(d + 12, pos, 12);
    s_wide_vc += 24u;
}

/* One line, vertex UVs (7, 3) and (9, 5) that the antialiased rule must ignore, colours c0 and c1. */
static void aal_line2(uint32_t c0, uint32_t c1, float x0, float y0, float x1, float y1) {
    const uint32_t at = s_wide_vc;
    aal_vtx(c0, 7.0f, 3.0f, x0, y0);
    aal_vtx(c1, 9.0f, 5.0f, x1, y1);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (1u << 16) | 2u);
}

static void aal_line(uint32_t color, float x0, float y0, float x1, float y1) {
    aal_line2(color, color, x0, y0, x1, y1);
}

/* The texture at `addr` (in RAM or VRAM), 8888, 2^wl x 2^hl texels with stride 2^wl; tfilter is
 * TEXFILTER's word, tfunc TEXFUNC's. */
static void aal_texture(uint32_t addr, uint32_t wl, uint32_t hl, uint32_t tfilter, uint32_t tfunc) {
    W(0xC2, 0u);                                                  /* TEXMODE: no swizzle, level 0 */
    W(0xC3, 3u);                                                  /* TEXFORMAT 8888 */
    W(0xA0, addr & 0x00FFFFFFu);
    W(0xA8, (1u << wl) | ((addr & 0xFF000000u) >> 8));
    W(0xB8, wl | (hl << 8));
    W(0xC6, tfilter);
    W(0xC7, 0x101u);                                              /* clamp both axes */
    W(0xC9, tfunc);
    W(0xCB, 0u);                                                  /* TEXFLUSH */
    W(0x1E, 1u);
}

/* Keep the same drawing coordinates as through mode. Scale down in the projection
 * and back up in the viewport so the vertices stay inside the X/Y planes. */
static void aal_begin(int aa) {
    static const float identity43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float proj[16] = { 1.0f/4096, 0, 0, 0, 0, 1.0f/4096, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    s_pc = LIST_WIDE;
    s_wide_vc = WIDE_VERTS;
    W(0x10, 0x080000u);
    W(0x13, 0u);
    W(0x9C, AAL_FB & 0x00FFFFFFu);
    W(0x9D, 512u | ((AAL_FB & 0xFF000000u) >> 8));
    W(0x9E, AAL_ZB & 0x00FFFFFFu);
    W(0x9F, 512u | ((AAL_ZB & 0xFF000000u) >> 8));
    W(0xD2, 3u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 511u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 511u);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0xE8, 0u);
    W(0xE9, 0u);
    W(0xD3, 0u);
    W(0x50, 1u);                                                  /* gouraud */
    W(0xC0, 0u);                                                  /* TEXMAPMODE: UV */
    W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, 0u); W(0x4B, 0u);
    if (s_aal_transform) {
        W(0x1C, 1u);
        W(0x42, f24(4096.0f)); W(0x43, f24(4096.0f)); W(0x44, 0u);
        W(0x45, f24(2048.0f)); W(0x46, f24(2048.0f)); W(0x47, 0u);
        W(0x4C, 2048u << 4); W(0x4D, 2048u << 4);
        matrix(0x3A, 0x3B, identity43, 12);
        matrix(0x3C, 0x3D, identity43, 12);
        matrix(0x3E, 0x3F, proj, 16);
        W(0x12, AAL_VT);
    } else {
        W(0x12, AAL_VT | (1u << 23));
    }
    W(0x25, aa ? 1u : 0u);
}

/* Blend readout: the source colour times source alpha over a destination weighted 0. */
static void aal_alpha_readout(void) {
    W(0x21, 1u);
    W(0xDF, 2u | (10u << 4));
    W(0xE1, 0u);
}

static void aal_end(const char *scenario) {
    W(0x25, 0u); W(0x1E, 0u); W(0x21, 0u); W(0x22, 0u);
    W(0x0F, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(LIST_WIDE, 0) == 0, scenario, "list did not reach END");
}

static uint32_t aal_px(int x, int y) {
    uint32_t v;
    memcpy(&v, SR_HOST(AAL_FB + ((uint32_t)y * 512u + (uint32_t)x) * 4u), 4);
    return v;
}

static void aal_fill(uint32_t (*colour)(int x, int y), int rows) {
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < 512; x++) {
            const uint32_t c = colour(x, y);
            memcpy(SR_HOST(AAL_FB + ((uint32_t)y * 512u + (uint32_t)x) * 4u), &c, 4);
        }
}

static uint32_t aal_black(int x, int y) { (void)x; (void)y; return 0u; }

/* The self-texture case's framebuffer: every channel varies from pixel to pixel. */
static uint32_t aal_pattern(int x, int y) {
    const uint32_t r = (uint32_t)(x * 7 + y * 3) & 255u, g = (uint32_t)(x * 5 + y * 11) & 255u;
    const uint32_t b = (uint32_t)(x * 13 + 40) & 255u;
    return r | g << 8 | b << 16;
}

/* The measured steep line, (38.375, 6.1875) to (42.0625, 17.8125): each pixel, its d, its alpha. */
typedef struct { int x, y; float d; int alpha; } AalPx;
static const AalPx k_aal_steep[] = {
    {38, 6, +0.026f, 122}, {38, 7, -0.291f, 53}, {39, 8, +0.392f, 28}, {39, 9, +0.074f, 109},
    {39, 10, -0.243f, 65}, {40, 11, +0.440f, 16}, {40, 12, +0.123f, 97}, {40, 13, -0.195f, 78},
    {41, 14, +0.488f, 4}, {41, 15, +0.171f, 85}, {41, 16, -0.146f, 90}, {41, 17, -0.463f, 9},
};
#define AAL_NSTEEP ((int)(sizeof k_aal_steep / sizeof k_aal_steep[0]))
/* The measured texel u at the steep line's pixels (nearest, a 512-texel u axis): x - sign(d). */
static const int k_aal_steep_u[][3] = {
    {38, 6, 37}, {38, 7, 39}, {39, 8, 38}, {39, 10, 40}, {40, 11, 39}, {40, 13, 41}, {41, 14, 40}, {41, 16, 42},
};

static void aal_steep(uint32_t color) { aal_line(color, 38.375f, 6.1875f, 42.0625f, 17.8125f); }

static const AalPx *aal_steep_at(int x, int y) {
    for (int i = 0; i < AAL_NSTEEP; i++)
        if (k_aal_steep[i].x == x && k_aal_steep[i].y == y) return &k_aal_steep[i];
    return NULL;
}

static void aal_textures(void) {
    for (uint32_t v = 0; v < 512u; v++)
        for (uint32_t u = 0; u < 512u; u++) {
            const uint32_t c = (u & 255u) | (v & 255u) << 8 | ((u >> 8) | (v >> 8) << 1) << 16 | 0xFF000000u;
            memcpy(SR_HOST(AAL_COORD + (v * 512u + u) * 4u), &c, 4);
        }
    for (uint32_t v = 0; v < 64u; v++)
        for (uint32_t u = 0; u < 512u; u++) {
            const uint32_t c = (32u * v + 16u) << 16 | 0xFF000000u;
            memcpy(SR_HOST(AAL_ROWS + (v * 512u + u) * 4u), &c, 4);
        }
    for (uint32_t i = 0; i < 256u; i++) {
        const uint32_t c = 0xFFFFFFFFu;
        memcpy(SR_HOST(AAL_WHITE + i * 4u), &c, 4);
    }
    for (uint32_t v = 0; v < 64u; v++)
        for (uint32_t u = 0; u < 256u; u++) {
            const uint32_t c = u | v << 8 | 0xFF000000u;
            memcpy(SR_HOST(AAL_NARROW + (v * 256u + u) * 4u), &c, 4);
        }
}

/* The texel (u, v) a pixel of a line drawn over AAL_COORD shows. */
static void aal_coord_at(int x, int y, int *u, int *v) {
    const uint32_t c = aal_px(x, y);
    *u = (int)(c & 0xFFu) | (int)((c >> 16) & 1u) << 8;
    *v = (int)((c >> 8) & 0xFFu) | (int)((c >> 17) & 1u) << 8;
}

/* The steep line's alphas (R of the readout) against the measurement; every other pixel of the
 * window x 30..50, y 0..24 stays black. want_r overrides the expected R
 * of a drawn pixel when nonnegative; msg, when set, replaces the failure text of a wrong alpha. */
static void aal_check_steep_alpha_msg(const char *scenario, int want_r, const char *msg) {
    for (int y = 0; y < 25; y++)
        for (int x = 30; x < 51; x++) {
            const AalPx *m = aal_steep_at(x, y);
            const int r = (int)(aal_px(x, y) & 0xFFu);
            if (!m) {
                if ((aal_px(x, y) & 0x00FFFFFFu) != 0u) {
                    fprintf(stderr, "%s: pixel (%d,%d) off the line is %08x\n", scenario, x, y, aal_px(x, y));
                    expect(0, scenario, "a pixel off the line was drawn");
                    return;
                }
                continue;
            }
            const int want = want_r >= 0 ? want_r : m->alpha;
            if (r != want) {
                fprintf(stderr, "%s: pixel (%d,%d) d=%+.3f alpha %d, measured %d\n", scenario, x, y,
                        (double)m->d, r, want);
                expect(0, scenario, msg ? msg
                                        : want_r >= 0 ? "a pixel's alpha after the texture function is not the measured one"
                                                      : "a coverage alpha is not the measured one");
                return;
            }
        }
}

static void aal_check_steep_alpha(const char *scenario, int want_r) {
    aal_check_steep_alpha_msg(scenario, want_r, NULL);
}

/* The texel step across the line the measured rule takes at a pixel whose centre lies d from it. */
static int aal_step(float d) { return d < 0.0f ? 1 : -1; }

static void test_ge_aa_lines_mode(int transform) {
    char name[64];
    const char *mode = transform ? "transform" : "through";
    s_aal_transform = transform;

    /* alpha: white, vertex alpha 255, 64 and 0 */
    static const uint32_t vcol[3] = { 0xFFFFFFFFu, 0x40FFFFFFu, 0x00FFFFFFu };
    for (int k = 0; k < 3; k++) {
        aal_fill(aal_black, 272);
        aal_begin(1);
        aal_alpha_readout();
        aal_steep(vcol[k]);
        snprintf(name, sizeof name, "aa_line[alpha-%s]", mode);
        aal_end(name);
        if (k > 0) snprintf(name, sizeof name, "aa_line[alpha-vertex-%s-%d]", mode, k == 1 ? 64 : 0);
        aal_check_steep_alpha(name, -1);
    }

    /* texel, nearest: x - sign(d), and v the row itself (the minor axis is x) */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_texture(AAL_COORD, 9u, 9u, 0u, 0x103u);
    aal_steep(0xFFFFFFFFu);
    snprintf(name, sizeof name, "aa_line[texel-nearest-%s]", mode);
    aal_end(name);
    for (size_t i = 0; i < sizeof k_aal_steep_u / sizeof k_aal_steep_u[0]; i++) {
        const int x = k_aal_steep_u[i][0], y = k_aal_steep_u[i][1];
        const uint32_t c = aal_px(x, y);
        const int u = (int)(c & 0xFFu) | (int)((c >> 16) & 1u) << 8, v = (int)((c >> 8) & 0xFFu);
        if (u != k_aal_steep_u[i][2] || v != y) {
            fprintf(stderr, "%s: pixel (%d,%d) read texel (%d,%d), measured (%d,%d)\n", name, x, y, u, v,
                    k_aal_steep_u[i][2], y);
            expect(0, name, "a texel is not the measured one");
            break;
        }
    }
}

/* Which pixels a line or line strip draws (#3340): a segment draws pixel (x, y) when it leaves the
 * pixel's diamond |X - (x + 0.5)| + |Y - (y + 0.5)| < 1/2 past its start and strictly before its
 * end. Ties move both ends toward +y if longer in x, toward +x otherwise (#6057). A strip
 * draws each segment on its own, so a pixel two segments both leave is drawn twice. The rule was
 * fitted to and predicts every measured draw of PSP-GE-AALINE-001 (PSP-3000, system software 6.61;
 * #3340, issuecomment-7290360090 and issuecomment-7291340849), antialiased or not, through or
 * transform mode. The measured geometries are private; these are this file's lines of the measured
 * kinds, and each pixel set below is the rule's:
 *   st            the measured steep line of #3325, whose last pixel (41, 17) the PSP lights;
 *   py13 .. nx2   lines whose last major-axis pixel is the end vertex's own: +y ending 13/16 into
 *                 the row and pyb 4/16 (measured: left out), +y 14/16 and 15/16, +x 14/16, -y and -x
 *                 2/16 into the pixel (measured: drawn);
 *   s0 .. s9      a zero-length line and lines of 0.28, 0.53, 0.81, 1.03, 1.56, 2.14, 2.80 and 1.31
 *                 px (also reversed): measured none, none, none, 1, 1, 2, 2, 2, 1 and 1 pixels;
 *   sk1, sk2      five-vertex strips of 1.6 to 1.8 px and 0.6 to 0.7 px segments: measured 6 and 2;
 *   strip2        a strip whose first and second segments both draw (39, 15), measured drawn twice.
 * Each draw adds a fixed 0x40 grey (fixed blend factors, A 0x404040 and B 0xFFFFFF) over black, so a
 * pixel drawn once reads one value and a pixel drawn twice another. The 1/16 grid a vertex is rounded
 * to is ge.c's choice; every vertex here lies on it. */
typedef struct {
    const char *name;
    int n;
    float v[5][2];
    int npx;
    int px[28][3];   /* x, y, how many times it is drawn */
} LinePixCase;
static const LinePixCase k_line_pix[] = {
    {"st", 2, {{38.375f, 6.1875f}, {42.0625f, 17.8125f}},
     12, {{38, 6, 1}, {38, 7, 1}, {39, 8, 1}, {39, 9, 1}, {39, 10, 1}, {40, 11, 1}, {40, 12, 1}, {40, 13, 1},
      {41, 14, 1}, {41, 15, 1}, {41, 16, 1}, {41, 17, 1}}},
    {"py14", 2, {{40.3125f, 6.25f}, {41.3125f, 15.875f}},
     10, {{40, 6, 1}, {40, 7, 1}, {40, 8, 1}, {40, 9, 1}, {40, 10, 1}, {40, 11, 1}, {40, 12, 1}, {41, 13, 1},
      {41, 14, 1}, {41, 15, 1}}},
    {"py13", 2, {{38.3125f, 6.25f}, {39.3125f, 16.8125f}},
     10, {{38, 6, 1}, {38, 7, 1}, {38, 8, 1}, {38, 9, 1}, {38, 10, 1}, {38, 11, 1}, {38, 12, 1}, {38, 13, 1},
      {39, 14, 1}, {39, 15, 1}}},
    {"py15", 2, {{42.3125f, 5.25f}, {43.3125f, 17.9375f}},
     13, {{42, 5, 1}, {42, 6, 1}, {42, 7, 1}, {42, 8, 1}, {42, 9, 1}, {42, 10, 1}, {42, 11, 1}, {42, 12, 1},
      {42, 13, 1}, {43, 14, 1}, {43, 15, 1}, {43, 16, 1}, {43, 17, 1}}},
    {"px14", 2, {{36.25f, 10.3125f}, {46.875f, 11.3125f}},
     11, {{36, 10, 1}, {37, 10, 1}, {38, 10, 1}, {39, 10, 1}, {40, 10, 1}, {41, 10, 1}, {42, 10, 1}, {43, 10, 1},
      {44, 11, 1}, {45, 11, 1}, {46, 11, 1}}},
    {"ny2", 2, {{44.3125f, 17.75f}, {45.3125f, 7.125f}},
     11, {{45, 7, 1}, {45, 8, 1}, {45, 9, 1}, {44, 10, 1}, {44, 11, 1}, {44, 12, 1}, {44, 13, 1}, {44, 14, 1},
      {44, 15, 1}, {44, 16, 1}, {44, 17, 1}}},
    {"nx2", 2, {{47.75f, 14.3125f}, {38.125f, 15.3125f}},
     10, {{41, 14, 1}, {42, 14, 1}, {43, 14, 1}, {44, 14, 1}, {45, 14, 1}, {46, 14, 1}, {47, 14, 1}, {38, 15, 1},
      {39, 15, 1}, {40, 15, 1}}},
    {"pyb", 2, {{37.3125f, 6.75f}, {38.3125f, 13.25f}},
     7, {{37, 6, 1}, {37, 7, 1}, {37, 8, 1}, {37, 9, 1}, {37, 10, 1}, {38, 11, 1}, {38, 12, 1}}},
    {"s0", 2, {{40.3125f, 10.3125f}, {40.3125f, 10.3125f}},
     0, {{0, 0, 0}}},
    {"s1", 2, {{40.3125f, 10.3125f}, {40.5625f, 10.4375f}},
     0, {{0, 0, 0}}},
    {"s2", 2, {{40.3125f, 10.3125f}, {40.8125f, 10.5f}},
     0, {{0, 0, 0}}},
    {"s3", 2, {{40.3125f, 10.3125f}, {41.0625f, 10.625f}},
     1, {{40, 10, 1}}},
    {"s4", 2, {{40.3125f, 10.3125f}, {41.3125f, 10.5625f}},
     1, {{40, 10, 1}}},
    {"s5", 2, {{40.6875f, 10.3125f}, {42.1875f, 10.75f}},
     2, {{40, 10, 1}, {41, 10, 1}}},
    {"s6", 2, {{40.4375f, 10.4375f}, {42.4375f, 11.1875f}},
     2, {{40, 10, 1}, {41, 10, 1}}},
    {"s7", 2, {{40.125f, 10.125f}, {42.625f, 11.375f}},
     2, {{40, 10, 1}, {41, 10, 1}}},
    {"s8", 2, {{40.3125f, 10.3125f}, {40.6875f, 11.5625f}},
     1, {{40, 10, 1}}},
    {"s9", 2, {{40.6875f, 11.5625f}, {40.3125f, 10.3125f}},
     1, {{40, 11, 1}}},
    {"sk1", 5, {{36.25f, 12.25f}, {37.75f, 12.875f}, {39.0625f, 11.6875f}, {40.5f, 12.5f}, {41.25f, 13.875f}},
     6, {{39, 11, 1}, {36, 12, 1}, {37, 12, 1}, {38, 12, 1}, {40, 12, 1}, {41, 13, 1}}},
    {"sk2", 5, {{44.25f, 8.25f}, {44.8125f, 8.5f}, {45.25f, 8.9375f}, {45.5f, 9.625f}, {45.9375f, 10.0f}},
     2, {{44, 8, 1}, {45, 9, 1}}},
    {"strip2", 4, {{36.25f, 6.25f}, {39.3125f, 15.875f}, {47.875f, 17.3125f}, {44.3125f, 7.125f}},
     28, {{36, 6, 1}, {36, 7, 1}, {44, 7, 1}, {36, 8, 1}, {44, 8, 1}, {37, 9, 1}, {45, 9, 1}, {37, 10, 1}, {45, 10, 1},
      {37, 11, 1}, {45, 11, 1}, {38, 12, 1}, {46, 12, 1}, {38, 13, 1}, {46, 13, 1}, {38, 14, 1}, {46, 14, 1},
      {39, 15, 2}, {47, 15, 1}, {40, 16, 1}, {41, 16, 1}, {42, 16, 1}, {43, 16, 1}, {44, 16, 1}, {45, 16, 1},
      {47, 16, 1}, {46, 17, 1}, {47, 17, 1}}},
    /* PSP-GE-EXACT-008, ln-thru-a/b and ln-xf-a/b (PSP-3000 6.61, boot 452), moved by (32, 2).
     * X8 lists the rows of eight consecutive columns, Y8 the columns of eight consecutive rows. */
#define X8(x,a,b,c,d,e,f,g,h) {x,a,1},{x+1,b,1},{x+2,c,1},{x+3,d,1},{x+4,e,1},{x+5,f,1},{x+6,g,1},{x+7,h,1}
#define Y8(y,a,b,c,d,e,f,g,h) {a,y,1},{b,y+1,1},{c,y+2,1},{d,y+3,1},{e,y+4,1},{f,y+5,1},{g,y+6,1},{h,y+7,1}
    {"ln00", 2, {{36.5, 6}, {44.5, 14}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"ln01", 2, {{44.5, 14}, {36.5, 6}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"ln02", 2, {{36, 6.5}, {44, 14.5}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"ln03", 2, {{44, 14.5}, {36, 6.5}}, 8, {X8(37,7,8,9,10,11,12,13,14)}},
    {"ln04", 2, {{36.25, 5.75}, {44.25, 13.75}}, 8, {X8(36,5,6,7,8,9,10,11,12)}},
    {"ln05", 2, {{44.25, 13.75}, {36.25, 5.75}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"ln06", 2, {{36.75, 6.25}, {44.75, 14.25}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"ln07", 2, {{44.75, 14.25}, {36.75, 6.25}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"ln08", 2, {{35.75, 6.25}, {43.75, 14.25}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"ln09", 2, {{43.75, 14.25}, {35.75, 6.25}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"ln10", 2, {{36.25, 6.75}, {44.25, 14.75}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"ln11", 2, {{44.25, 14.75}, {36.25, 6.75}}, 8, {X8(37,7,8,9,10,11,12,13,14)}},
    {"ln12", 2, {{36.5, 6}, {42.25, 11.75}}, 5, {{37,6,1},{38,7,1},{39,8,1},{40,9,1},{41,10,1}}},
    {"ln13", 2, {{42.25, 11.75}, {36.5, 6}}, 6, {{37,6,1},{38,7,1},{39,8,1},{40,9,1},{41,10,1},{42,11,1}}},
    {"ln14", 2, {{36.5, 6}, {37, 6.5}}, 0, {{0,0,0}}},
    {"ln15", 2, {{37, 6.5}, {36.5, 6}}, 1, {{37,6,1}}},
    {"ln16", 2, {{44.5, 6}, {36.5, 14}}, 8, {X8(37,13,12,11,10,9,8,7,6)}},
    {"ln17", 2, {{36.5, 14}, {44.5, 6}}, 8, {X8(37,13,12,11,10,9,8,7,6)}},
    {"ln18", 2, {{44, 6.5}, {36, 14.5}}, 8, {X8(37,13,12,11,10,9,8,7,6)}},
    {"ln19", 2, {{36, 14.5}, {44, 6.5}}, 8, {X8(36,14,13,12,11,10,9,8,7)}},
    {"ln20", 2, {{44.25, 6.25}, {36.25, 14.25}}, 8, {X8(37,13,12,11,10,9,8,7,6)}},
    {"ln21", 2, {{36.25, 14.25}, {44.25, 6.25}}, 8, {X8(36,14,13,12,11,10,9,8,7)}},
    {"ln22", 2, {{44.75, 5.75}, {36.75, 13.75}}, 8, {X8(37,13,12,11,10,9,8,7,6)}},
    {"ln23", 2, {{36.75, 13.75}, {44.75, 5.75}}, 8, {X8(37,13,12,11,10,9,8,7,6)}},
    {"ln24", 2, {{43.75, 6.75}, {35.75, 14.75}}, 8, {X8(36,14,13,12,11,10,9,8,7)}},
    {"ln25", 2, {{35.75, 14.75}, {43.75, 6.75}}, 8, {X8(36,14,13,12,11,10,9,8,7)}},
    {"ln26", 2, {{44.5, 6}, {38.75, 11.75}}, 6, {{44,6,1},{43,7,1},{42,8,1},{41,9,1},{40,10,1},{39,11,1}}},
    {"ln27", 2, {{38.75, 11.75}, {44.5, 6}}, 6, {{44,6,1},{43,7,1},{42,8,1},{41,9,1},{40,10,1},{39,11,1}}},
    {"ln28", 2, {{44, 8.5}, {36, 8.5}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"ln29", 2, {{36, 8.5}, {44, 8.5}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"ln30", 2, {{44, 8.5}, {36, 11}}, 8, {X8(36,10,10,10,9,9,9,8,8)}},
    {"ln31", 2, {{36, 11}, {44, 8.5}}, 8, {X8(36,10,10,10,9,9,9,8,8)}},
    {"ln32", 2, {{44, 8.5}, {36, 6}}, 8, {X8(36,6,6,6,7,7,7,8,8)}},
    {"ln33", 2, {{36, 6}, {44, 8.5}}, 8, {X8(36,6,6,6,7,7,7,8,8)}},
    {"ln34", 2, {{38.5, 14}, {38.5, 6}}, 8, {Y8(6,38,38,38,38,38,38,38,38)}},
    {"ln35", 2, {{38.5, 6}, {38.5, 14}}, 8, {Y8(6,38,38,38,38,38,38,38,38)}},
    {"ln36", 2, {{44.25, 8.75}, {36, 8.75}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"ln37", 2, {{36, 8.75}, {44.25, 8.75}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"ln38", 2, {{38.25, 6.75}, {38.25, 15}}, 9, {{38,6,1},Y8(7,38,38,38,38,38,38,38,38)}},
    {"ln39", 2, {{38.25, 15}, {38.25, 6.75}}, 8, {Y8(7,38,38,38,38,38,38,38,38)}},
    {"ln40", 2, {{44.25, 8.75}, {36, 11}}, 8, {X8(36,10,10,10,10,9,9,9,8)}},
    {"ln41", 2, {{36, 11}, {44.25, 8.75}}, 8, {X8(36,10,10,10,10,9,9,9,8)}},
    {"ln42", 2, {{44.25, 8.75}, {36, 6.5}}, 8, {X8(36,6,6,7,7,7,8,8,8)}},
    {"ln43", 2, {{36, 6.5}, {44.25, 8.75}}, 8, {X8(36,6,6,7,7,7,8,8,8)}},
    {"ln44", 2, {{38.25, 6.75}, {41, 15}}, 9, {{38,6,1},Y8(7,38,38,39,39,39,40,40,40)}},
    {"ln45", 2, {{41, 15}, {38.25, 6.75}}, 8, {Y8(7,38,38,39,39,39,40,40,40)}},
    {"ln46", 2, {{36, 8.25}, {44.75, 8.25}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"ln47", 2, {{44.75, 8.25}, {36, 8.25}}, 9, {X8(36,8,8,8,8,8,8,8,8),{44,8,1}}},
    {"ln48", 2, {{38.75, 15}, {38.75, 6.25}}, 9, {{38,6,1},Y8(7,38,38,38,38,38,38,38,38)}},
    {"ln49", 2, {{38.75, 6.25}, {38.75, 15}}, 9, {{38,6,1},Y8(7,38,38,38,38,38,38,38,38)}},
    {"ln50", 2, {{36, 6}, {44.75, 8.25}}, 8, {X8(36,6,6,6,6,7,7,7,7)}},
    {"ln51", 2, {{44.75, 8.25}, {36, 6}}, 9, {X8(36,6,6,6,6,7,7,7,7),{44,8,1}}},
    {"ln52", 2, {{36, 11}, {44.75, 8.25}}, 8, {X8(36,10,10,10,9,9,9,8,8)}},
    {"ln53", 2, {{44.75, 8.25}, {36, 11}}, 9, {X8(36,10,10,10,9,9,9,8,8),{44,8,1}}},
    {"ln54", 2, {{41, 15}, {38.75, 6.25}}, 9, {{38,6,1},Y8(7,39,39,39,39,40,40,40,40)}},
    {"ln55", 2, {{38.75, 6.25}, {41, 15}}, 9, {{38,6,1},Y8(7,39,39,39,39,40,40,40,40)}},
    {"ln56", 2, {{36.5, 6}, {44.5, 10}}, 8, {X8(36,6,6,7,7,8,8,9,9)}},
    {"ln57", 2, {{44.5, 10}, {36.5, 6}}, 8, {X8(37,6,7,7,8,8,9,9,10)}},
    {"ln58", 2, {{36.5, 6}, {44.5, 7}}, 8, {X8(36,6,6,6,6,6,6,6,6)}},
    {"ln59", 2, {{44.5, 7}, {36.5, 6}}, 8, {X8(37,6,6,6,6,6,6,6,7)}},
    {"ln60", 2, {{36.5, 6.5}, {44.5, 14.5}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"ln61", 2, {{44.5, 14.5}, {36.5, 6.5}}, 8, {X8(37,7,8,9,10,11,12,13,14)}},
    {"ln62", 2, {{36, 6}, {44, 14}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"ln63", 2, {{44, 14}, {36, 6}}, 8, {X8(36,6,7,8,9,10,11,12,13)}},
    {"strip00", 3, {{44, 8.5}, {40, 8.5}, {36, 8.5}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"strip01", 3, {{36, 8.5}, {40, 8.5}, {44, 8.5}}, 8, {X8(36,8,8,8,8,8,8,8,8)}},
    {"strip02", 3, {{47, 8.75}, {44.25, 8.75}, {36, 8.75}}, 11, {X8(36,8,8,8,8,8,8,8,8),{44,8,1},{45,8,1},{46,8,1}}},
    {"strip03", 3, {{36, 8.75}, {44.25, 8.75}, {47, 8.75}}, 11, {X8(36,8,8,8,8,8,8,8,8),{44,8,1},{45,8,1},{46,8,1}}},
    {"strip04", 3, {{36, 8.25}, {44.75, 8.25}, {47, 8.25}}, 11, {X8(36,8,8,8,8,8,8,8,8),{44,8,1},{45,8,1},{46,8,1}}},
    {"strip05", 3, {{47, 8.25}, {44.75, 8.25}, {36, 8.25}}, 11, {X8(36,8,8,8,8,8,8,8,8),{44,8,1},{45,8,1},{46,8,1}}},
    {"strip06", 3, {{36.5, 6}, {40.5, 10}, {44.5, 14}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"strip07", 3, {{44.5, 14}, {40.5, 10}, {36.5, 6}}, 8, {X8(37,6,7,8,9,10,11,12,13)}},
    {"strip08", 3, {{36.5, 6}, {40.5, 10}, {44.5, 6}}, 8, {X8(37,6,7,8,9,9,8,7,6)}},
    {"strip09", 3, {{44.5, 6}, {40.5, 10}, {36.5, 6}}, 8, {X8(37,6,7,8,9,9,8,7,6)}},
    {"strip10", 3, {{36, 6.5}, {40, 10.5}, {44, 6.5}}, 8, {X8(36,6,7,8,9,10,9,8,7)}},
    {"strip11", 3, {{44, 6.5}, {40, 10.5}, {36, 6.5}}, 8, {X8(37,7,8,9,10,9,8,7,6)}},
    {"strip12", 5, {{40.5, 5}, {45.5, 10}, {40.5, 15}, {35.5, 10}, {40.5, 5}}, 20,
        {Y8(5,40,39,38,37,36,36,37,38),{39,13,1},{40,14,1},
        Y8(5,41,42,43,44,45,45,44,43),{42,13,1},{41,14,1}}},
    {"strip13", 5, {{40.5, 5}, {35.5, 10}, {40.5, 15}, {45.5, 10}, {40.5, 5}}, 20,
        {Y8(5,40,39,38,37,36,36,37,38),{39,13,1},{40,14,1},
        Y8(5,41,42,43,44,45,45,44,43),{42,13,1},{41,14,1}}},
    {"strip14", 3, {{44.5, 14}, {40.5, 10}, {36.5, 14}}, 8, {X8(37,13,12,11,10,10,11,12,13)}},
    {"strip15", 3, {{36.5, 14}, {40.5, 10}, {44.5, 14}}, 8, {X8(37,13,12,11,10,10,11,12,13)}},
    /* A 45-degree segment and a flatter one that meet on a pixel's left corner. Each leaves that pixel out (ln18's end and
     * ln30's start), so the strip has a gap at (44, 10), on a PSP too (PSP-GE-LINE-001 cn-thru). */
    {"strip-turn", 3, {{48, 6.5}, {44, 10.5}, {36, 13}}, 12, {{48,6,1},{47,7,1},{46,8,1},{45,9,1},X8(36,12,12,12,11,11,11,10,10)}},
#undef X8
#undef Y8
};

static void test_ge_line_pixels_mode(int transform, int aa) {
    char name[64];
    s_aal_transform = transform;
    for (size_t k = 0; k < sizeof k_line_pix / sizeof k_line_pix[0]; k++) {
        const LinePixCase *c = &k_line_pix[k];
        aal_fill(aal_black, 32);
        aal_begin(aa);
        W(0x21, 1u);
        W(0xDF, 10u | (10u << 4));                                    /* fixed A and B, add */
        W(0xE0, 0x404040u);
        W(0xE1, 0xFFFFFFu);
        const uint32_t at = s_wide_vc;
        for (int i = 0; i < c->n; i++) aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, c->v[i][0], c->v[i][1]);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (2u << 16) | (uint32_t)c->n);                         /* line strip */
        snprintf(name, sizeof name, "line_pixels[%s-%s-%s]", c->name, transform ? "transform" : "through",
                 aa ? "aa" : "plain");
        aal_end(name);
        uint32_t once = 0u, twice = 0u;
        int failed = 0;
        for (int y = 0; y < 25 && !failed; y++)
            for (int x = 30; x < 51; x++) {
                int want = 0;
                for (int i = 0; i < c->npx; i++)
                    if (c->px[i][0] == x && c->px[i][1] == y) want = c->px[i][2];
                const uint32_t got = aal_px(x, y) & 0x00FFFFFFu;
                uint32_t *seen = want == 1 ? &once : want == 2 ? &twice : NULL;
                const int bad = want == 0 ? got != 0u : got == 0u || (*seen != 0u && got != *seen);
                if (!bad && seen) *seen = got;
                if (bad || (once != 0u && once == twice)) {
                    fprintf(stderr, "%s: pixel (%d,%d) reads %06x, the rule draws it %d time%s\n", name, x, y,
                            got, want, want == 1 ? "" : "s");
                    expect(0, name, want == 0   ? "a pixel the segment never leaves the diamond of was drawn"
                                    : got == 0u ? "a pixel the segment leaves the diamond of was not drawn"
                                                : "a pixel is not drawn as many times as the rule says");
                    failed = 1;
                    break;
                }
            }
    }
    s_aal_transform = 0;
}

/* The pixels one white line draws alone, in a 64x64 corner of the target: *n of them, in the order of
 * its major axis, from its start to its end. */
static int line_alone(const float v[4], int px[80][2]) {
    for (int y = 0; y < 64; y++) memset(SR_HOST(AAL_FB + (uint32_t)y * 512u * 4u), 0, 64u * 4u);
    aal_begin(0);
    aal_line(0xFFFFFFFFu, v[0], v[1], v[2], v[3]);
    aal_end("line_ties");
    const int xmajor = fabsf(v[2] - v[0]) >= fabsf(v[3] - v[1]);
    const int back = xmajor ? v[2] < v[0] : v[3] < v[1];
    int n = 0;
    for (int i = 0; i < 64; i++)
        for (int j = 0; j < 64; j++) {
            const int p = back ? 63 - i : i, x = xmajor ? p : j, y = xmajor ? j : p;
            if (aal_px(x, y) == 0u || n == 80) continue;
            px[n][0] = x; px[n][1] = y; n++;
        }
    return n;
}

/* Direct diamond intersection in x+y and x-y. For half-pixel endpoints at most 30 pixels
 * apart, 1/1024 is smaller than any nonzero distance from a line to a diamond corner. */
static int line_exits(const float v[4], int x, int y) {
    const double dx = v[2] - v[0], dy = v[3] - v[1];
    const int step_x = fabs(dx) <= fabs(dy);
    const double ax = v[0] - x - 0.5 + (step_x ? 1.0 / 1024 : 0);
    const double ay = v[1] - y - 0.5 + (step_x ? 0 : 1.0 / 1024);
    double enter = 0, leave = 1;
    for (int s = -1; s <= 1; s += 2) {
        const double a = ax + s * ay, d = dx + s * dy;
        if (d == 0) {
            if (fabs(a) >= 0.5) return 0;
        } else {
            const double t0 = (-0.5 - a) / d, t1 = (0.5 - a) / d;
            enter = fmax(enter, fmin(t0, t1));
            leave = fmin(leave, fmax(t0, t1));
        }
    }
    return enter < leave && leave < 1;
}

/* PSP-GE-EXACT-008 (#6057): lines between pixels and strips that share a corner. */
static void test_ge_line_ties(void) {
    /* Start, end, and the first and last pixel of a line that draws one pixel per column or row. */
    static const struct { const char *name; float v[4]; int n, first[2], last[2]; } lines[] = {
        {"down-right between pixels", {10.5f, 10.0f, 50.5f, 50.0f}, 40, {11, 10}, {50, 49}},
        {"up-left between pixels", {50.5f, 50.0f, 10.5f, 10.0f}, 40, {50, 49}, {11, 10}},
        {"down-right, a half lower", {10.0f, 10.5f, 50.0f, 50.5f}, 40, {10, 10}, {49, 49}},
        {"up-left, a half lower", {50.0f, 50.5f, 10.0f, 10.5f}, 40, {50, 50}, {11, 11}},
        {"up-right", {10.5f, 50.0f, 50.5f, 10.0f}, 40, {11, 49}, {50, 10}},
        {"down-left", {50.5f, 10.0f, 10.5f, 50.0f}, 40, {50, 10}, {11, 49}},
        {"on whole pixels", {10.0f, 10.0f, 50.0f, 50.0f}, 40, {10, 10}, {49, 49}},
        {"on whole pixels, back", {50.0f, 50.0f, 10.0f, 10.0f}, 40, {49, 49}, {10, 10}},
        /* ln-long-back of PSP-GE-FAMILY-001 (#5718): a PSP leaves out the pixel whose left corner a
         * flat line starts on when it runs left. The far end lies off the screen there. */
        {"left from a pixel's left corner", {50.0f, 9.5f, 10.0f, 9.5f}, 40, {49, 9}, {10, 9}},
        {"left and down from a pixel's left corner", {12.0f, 6.5f, 4.0f, 9.0f}, 8, {11, 6}, {4, 8}},
        {"left and up from a pixel's left corner", {12.0f, 6.5f, 4.0f, 4.0f}, 8, {11, 6}, {4, 4}},
        {"up from a pixel's top corner", {9.5f, 50.0f, 9.5f, 10.0f}, 40, {9, 49}, {9, 10}},
        {"left from a lower left edge", {12.25f, 6.75f, 4.0f, 6.75f}, 8, {11, 6}, {4, 6}},
        {"down from a lower left edge", {6.25f, 4.75f, 6.25f, 13.0f}, 9, {6, 4}, {6, 12}},
        {"right to an upper right edge", {4.0f, 6.25f, 12.75f, 6.25f}, 8, {4, 6}, {11, 6}},
        {"up to an upper right edge", {6.75f, 13.0f, 6.75f, 4.25f}, 9, {6, 12}, {6, 4}},
    };
    int px[80][2];
    char name[96];
    s_aal_transform = 0;
    for (size_t k = 0; k < sizeof lines / sizeof lines[0]; k++) {
        const int n = line_alone(lines[k].v, px);
        snprintf(name, sizeof name, "line_ties[%s]", lines[k].name);
        const int ok = n == lines[k].n && px[0][0] == lines[k].first[0] && px[0][1] == lines[k].first[1] &&
                       px[n - 1][0] == lines[k].last[0] && px[n - 1][1] == lines[k].last[1];
        if (!ok)
            fprintf(stderr, "%s: %d pixels, (%d,%d) to (%d,%d)\n", name, n, n ? px[0][0] : -1, n ? px[0][1] : -1,
                    n ? px[n - 1][0] : -1, n ? px[n - 1][1] : -1);
        expect(ok, name, "the line does not draw its pixels");
    }

    /* Strip 904 has strip-turn's gap, at (42,19). Check every pixel of all 4000 segments. */
    uint32_t seed = 5935u;
    int wrong = 0;
    for (int strip = 0; strip < 1000; strip++) {
        const uint32_t span = (strip & 1) ? 5u : 61u;
        float v[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        for (int i = 0; i < 5; i++) {
            v[0] = v[2]; v[1] = v[3];
            seed = seed * 1664525u + 1013904223u; v[2] = 16.0f + 0.5f * (float)((seed >> 16) % span);
            seed = seed * 1664525u + 1013904223u; v[3] = 16.0f + 0.5f * (float)((seed >> 16) % span);
            if (i == 0) continue;
            line_alone(v, px);
            for (int y = 0; y < 64; y++)
                for (int x = 0; x < 64; x++)
                    if ((aal_px(x, y) != 0) != line_exits(v, x, y) && !wrong++)
                        fprintf(stderr, "line_ties[strips]: strip %d line %d, wrong pixel (%d,%d)\n", strip, i, x, y);
        }
    }
    expect(wrong == 0, "line_ties[strips]", "strip pixels differ from diamond exits");

    /* Lines shorter than a tenth of a pixel, off the 1/16 grid: a pixel one draws is the one it lies in,
     * to within the 1/32 that rounding to the grid can move an end. */
    int drawn = 0, away = 0;
    for (int i = 0; i < 4000; i++) {
        float r[4], v[4];
        for (int j = 0; j < 4; j++) { seed = seed * 1664525u + 1013904223u; r[j] = (float)(seed >> 12) / 1048576.0f; }
        v[0] = 30.0f + r[0]; v[1] = 30.0f + r[1];
        v[2] = v[0] + (r[2] - 0.5f) * 0.14f; v[3] = v[1] + (r[3] - 0.5f) * 0.14f;
        const int n = line_alone(v, px);
        drawn += n;
        for (int j = 0; j < n; j++) {
            const float lx = fminf(v[0], v[2]), hx = fmaxf(v[0], v[2]), ly = fminf(v[1], v[3]), hy = fmaxf(v[1], v[3]);
            if ((float)px[j][0] <= hx + 0.03125f && (float)px[j][0] + 1.0f >= lx - 0.03125f &&
                (float)px[j][1] <= hy + 0.03125f && (float)px[j][1] + 1.0f >= ly - 0.03125f) continue;
            if (!away++)
                fprintf(stderr, "line_ties[tiny]: (%.4f,%.4f) to (%.4f,%.4f) draws (%d,%d)\n", (double)v[0], (double)v[1],
                        (double)v[2], (double)v[3], px[j][0], px[j][1]);
        }
    }
    if (away) fprintf(stderr, "line_ties[tiny]: %d of %d pixels lie elsewhere\n", away, drawn);
    expect(drawn > 100 && away == 0, "line_ties[tiny]", "a tiny line's pixel is not where the line is");
}

static void test_ge_line_pixels(void) {
    test_ge_line_ties();
    for (int transform = 0; transform < 2; transform++)
        for (int aa = 0; aa < 2; aa++) test_ge_line_pixels_mode(transform, aa);
}

/* #5674: a line that starts or ends far off the screen is drawn on it to its end. A PSP drew all 16
 * columns of a window more than 3,700 pixels from one end of such a line and close to the other, from
 * either direction and on a slightly sloped line too. Each case is one line and the pixels along its
 * major axis that must be lit, inside a scissor of columns 100 to 399 where it has one; the pixels
 * beside them stay black. */
static void test_ge_long_lines(void) {
    static const struct { const char *name; float x0, y0, x1, y1; int scissor, lo, hi; } cases[] = {
        {"to-the-right", -1790.0f, 100.5f, 410.0f, 100.5f, 0, 0, 409},
        {"to-the-left", 410.0f, 100.5f, -1790.0f, 100.5f, 0, 0, 409},
        {"across", -2040.0f, 100.5f, 2040.0f, 100.5f, 0, 0, 511},
        {"across-to-the-left", 2040.0f, 100.5f, -2040.0f, 100.5f, 0, 0, 511},
        {"sloped", -2040.0f, 60.25f, 480.0f, 110.75f, 0, 0, 479},
        {"down", 200.5f, -2040.0f, 200.5f, 250.0f, 0, 0, 249},
        {"up", 200.5f, 2040.0f, 200.5f, 20.25f, 0, 21, 271},   /* ends before it leaves pixel 20's diamond (#3340) */
        {"scissor", -2040.0f, 100.5f, 2040.0f, 100.5f, 1, 100, 399},
        {"off-screen", -2040.0f, 100.5f, -3.0f, 100.5f, 0, 0, -1},
    };
    for (int transform = 0; transform < 2; transform++) {
        s_aal_transform = transform;
        for (int aa = 0; aa < 2; aa++) {
            for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
                char name[64];
                snprintf(name, sizeof name, "long_line[%s-%s%s]", cases[k].name, transform ? "transform" : "through",
                         aa ? "-aa" : "");
                const int xmajor = fabsf(cases[k].x1 - cases[k].x0) > fabsf(cases[k].y1 - cases[k].y0);
                const int n = xmajor ? 512 : 272;
                aal_fill(aal_black, 272);
                aal_begin(aa);
                if (cases[k].scissor) { W(0xD4, 100u); W(0xD5, (271u << 10) | 399u); }
                aal_line(0xFFFFFFFFu, cases[k].x0, cases[k].y0, cases[k].x1, cases[k].y1);
                aal_end(name);
                for (int p = 0; p < n; p++) {
                    int lit = 0;
                    for (int q = 0; q < (xmajor ? 272 : 512); q++)
                        lit += (xmajor ? aal_px(p, q) : aal_px(q, p)) != 0u;
                    const int want = p >= cases[k].lo && p <= cases[k].hi;
                    if (lit != want) {
                        fprintf(stderr, "%s: %s %d has %d pixels, want %d\n", name, xmajor ? "column" : "row", p, lit,
                                want);
                        expect(0, name, "a long line is not drawn to its end");
                        break;
                    }
                }
            }
        }
    }
    s_aal_transform = 0;
}

/* The current list's vertices from `at` as PRIMs: `n` of them, the first command with `first` and each
 * later one, of type 7, with up to `step`. VADDR is set once, or for every command with `resend`. */
static void prim_split(uint32_t type, uint32_t at, uint32_t n, uint32_t first, uint32_t step, int resend) {
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (type << 16) | first);
    for (uint32_t done = first; done < n;) {
        const uint32_t k = n - done < step ? n - done : step;
        if (resend) W(0x01, (at + done * 24u) & 0x00FFFFFFu);
        W(0x04, (7u << 16) | k);
        done += k;
    }
}

/* #5672: a PRIM of type 7 that has nothing it can go on with draws nothing, and still uses up its
 * vertices: before any PRIM of the run (so this runs first), and in through mode after a transform-mode
 * vertex outside the GE's drawing space, which has no place on the screen. Neither is measured. */
static void test_ge_prim_continue_nothing(int first) {
    const char *name = first ? "prim_continue[no-primitive]" : "prim_continue[no-place]";
    s_aal_transform = !first;
    aal_fill(aal_black, 272);
    aal_begin(0);
    const uint32_t at = s_wide_vc;
    if (!first) aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, -3000.0f, 50.0f);
    for (int i = 0; i < 4; i++) aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 100.0f + 40.0f * (float)(i & 1), 50.0f + 40.0f * (float)(i >> 1));
    W(0x01, at & 0x00FFFFFFu);
    uint32_t used = 4u;
    if (!first) {
        W(0x04, (4u << 16) | 1u);
        W(0x12, AAL_VT | (1u << 23));
        used = 5u;
    }
    W(0x04, (7u << 16) | 4u);
    aal_end(name);
    s_aal_transform = 0;
    int lit = 0;
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 512; x++) lit += aal_px(x, y) != 0u;
    expect(lit == 0, name, "a type 7 with nothing to go on with drew something");
    expect(ge_state_ptr()->vaddr == at + used * 24u, name, "its vertices were not used up");
}

/* A first vertex whose index or bytes lie outside guest memory leaves nothing to go on with. */
static void test_ge_prim_continue_outside(void) {
    for (int indexed = 0; indexed < 2; indexed++) {
        const char *name = indexed ? "prim_continue[index-outside]" : "prim_continue[vertex-outside]";
        aal_fill(aal_black, 272);
        aal_begin(0);
        const uint32_t at = s_wide_vc;
        aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 140.0f, 50.0f);
        aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 100.0f, 90.0f);
        W(0x01, at & 0x00FFFFFFu);
        if (indexed) {
            W(0x12, AAL_VT | (2u << 11) | (1u << 23));
            W(0x10, 0x0C0000u); W(0x02, 0u);                          /* the first byte past main RAM */
        } else {
            W(0x10, 0x0B0000u); W(0x01, 0xFFFFF8u);                   /* its last 8 bytes */
        }
        W(0x04, (3u << 16) | 1u);
        W(0x12, AAL_VT | (1u << 23));
        W(0x10, 0x080000u); W(0x01, at & 0x00FFFFFFu);
        W(0x04, (7u << 16) | 2u);
        aal_end(name);
        int lit = 0;
        for (int y = 0; y < 272; y++)
            for (int x = 0; x < 512; x++) lit += aal_px(x, y) != 0u;
        expect(lit == 0, name, "a type 7 went on with a vertex outside guest memory");
    }
}

/* #5672: a PRIM of type 7 goes on with the primitive before it. First the draws of a PSP recording
 * (pspautotests gpu/primitives/continue): the corners of a 40x40 square, one in the first command and the
 * rest in the second. `lit` is how many pixels the recording shows, and `on` and `off` a pixel of the
 * square it shows lit and one it shows black. Then every type cut into commands in several ways, through
 * and transform mode, with and without indices, each kind of triangle culled both ways: the picture must
 * be the one PRIM's. */
static void test_ge_prim_continue(void) {
    static const struct { const char *name; uint32_t type, n; int resend, lit, on[2], off[2]; } cases[] = {
        {"points", 0u, 4u, 1, 4, {0, 0}, {39, 0}},
        {"lines", 1u, 4u, 1, 80, {39, 0}, {39, 20}},
        {"line-strip", 2u, 4u, 1, 120, {20, 0}, {0, 20}},
        {"triangles", 3u, 4u, 1, 820, {20, 20}, {10, 30}},
        {"strip", 4u, 4u, 1, 1220, {10, 30}, {0, 20}},
        {"fan", 5u, 4u, 1, 1600, {0, 20}, {-1, 0}},
        {"sprite", 6u, 2u, 1, 1600, {10, 30}, {-1, 0}},
        {"fan-one-address", 5u, 4u, 0, 1600, {0, 20}, {-1, 0}},
    };
    static const float corner[4][2] = { {0.0f, 0.0f}, {40.0f, 0.0f}, {40.0f, 40.0f}, {0.0f, 40.0f} };
    char name[96];
    for (int transform = 0; transform < 2; transform++) {
        s_aal_transform = transform;
        for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
            snprintf(name, sizeof name, "prim_continue[%s-%s]", cases[k].name, transform ? "transform" : "through");
            aal_fill(aal_black, 272);
            aal_begin(0);
            const uint32_t at = s_wide_vc;
            for (uint32_t i = 0; i < cases[k].n; i++) {
                const float *c = corner[cases[k].type == 6u ? 2u * i : i];
                aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 100.0f + c[0], 50.0f + c[1]);
            }
            prim_split(cases[k].type, at, cases[k].n, 1u, 3u, cases[k].resend);
            aal_end(name);
            int lit = 0;
            for (int y = 0; y < 272; y++)
                for (int x = 0; x < 512; x++) lit += aal_px(x, y) != 0u;
            if (lit != cases[k].lit || !aal_px(100 + cases[k].on[0], 50 + cases[k].on[1]) ||
                aal_px(100 + cases[k].off[0], 50 + cases[k].off[1])) {
                fprintf(stderr, "%s: %d pixels, recorded %d\n", name, lit, cases[k].lit);
                expect(0, name, "the continued primitive is not the recorded one");
            }
        }

        static uint32_t whole[96][160];
        static const uint32_t cuts[][2] = { {1u, 1u}, {2u, 1u}, {3u, 2u}, {4u, 3u}, {5u, 9u}, {0u, 4u} };
        for (uint32_t type = 0; type < 7u; type++)
            for (uint32_t cull = 0; cull < 3u; cull++)              /* off, and each front face */
                for (int indexed = 0; indexed < 2; indexed++) {
                    unsigned drawn = 0;
                    for (size_t cut = 0; cut < 1u + sizeof cuts / sizeof cuts[0]; cut++) {
                        snprintf(name, sizeof name, "prim_continue[type-%u-cull-%u-%s-%s-cut-%u]", type, cull,
                                 indexed ? "indexed" : "plain", transform ? "transform" : "through", (unsigned)cut);
                        aal_fill(aal_black, 272);
                        aal_begin(0);
                        W(0x1D, cull ? 1u : 0u);
                        W(0x9B, cull == 2u ? 1u : 0u);
                        const uint32_t at = s_wide_vc;
                        for (uint32_t i = 0; i < 12u; i++) {        /* a zigzag, or a turn around the hub */
                            const float a = 0.5f * (float)i;
                            const float x = type == 5u && i ? 70.0f + 40.0f * cosf(a) : 10.0f + 10.0f * (float)i;
                            const float y = type == 5u && i ? 45.0f + 40.0f * sinf(a) : i & 1u ? 80.0f : 10.0f + 2.0f * (float)i;
                            aal_vtx(0xFF000000u | (i * 20u) << 8 | (255u - i * 20u), 0.0f, 0.0f, x, y);
                            const uint8_t index = (uint8_t)i;
                            memcpy(SR_HOST(AAL_NARROW + i), &index, 1);
                        }
                        if (indexed) {
                            W(0x12, (AAL_VT | (1u << 11)) | (transform ? 0u : 1u << 23));
                            W(0x02, AAL_NARROW & 0x00FFFFFFu);
                            W(0x10, (AAL_NARROW >> 8) & 0x0F0000u);
                            W(0x02, AAL_NARROW & 0x00FFFFFFu);
                            W(0x10, 0x080000u);
                        }
                        const uint32_t n = 12u;
                        /* An indexed command moves IADDR alone, so VADDR is set once. */
                        if (cut == 0) prim_split(type, at, n, n, 1u, 0);
                        else prim_split(type, at, n, cuts[cut - 1][0], cuts[cut - 1][1], 0);
                        aal_end(name);
                        for (int y = 0; y < 96; y++)
                            for (int x = 0; x < 160; x++) {
                                if (cut == 0) {
                                    whole[y][x] = aal_px(x, y);
                                    drawn += whole[y][x] != 0u;
                                } else if (aal_px(x, y) != whole[y][x]) {
                                    fprintf(stderr, "%s: pixel (%d,%d) reads %06x, in one PRIM %06x\n", name, x, y,
                                            aal_px(x, y), whole[y][x]);
                                    expect(0, name, "a primitive cut into commands is not the one PRIM's");
                                    y = 96;
                                    break;
                                }
                            }
                    }
                    /* A zigzag strip faces one way, so one of the culled pictures may be empty. */
                    if (!cull) expect(drawn >= 6u, name, "vacuous: the PRIM draws nothing");
                }
    }
    s_aal_transform = 0;
}

/* #5776: what lies between a primitive and the type 7 that goes on with it. On a PSP-3000 the vertices
 * before the change stay as they were transformed and the new ones follow it. Each row draws a primitive
 * in two commands with one change between them, for a strip, a fan, a line strip, a sprite and a triangle
 * whose vertices are split, and holds the picture to one PRIM whose new vertices are already where (and
 * what) the change makes them. The last two rows are not measured by themselves: the kept vertices of a
 * triangle the near plane cuts stay in place too. */
enum { PCS_WORLD, PCS_VIEW, PCS_CENTRE, PCS_OFFSET, PCS_TEXSCALE, PCS_FORMAT, PCS_SMOOTH, PCS_TO_THROUGH,
       PCS_TO_TRANSFORM, PCS_LIST_END, PCS_CENTRE_CUT, PCS_TO_TRANSFORM_CUT, PCS_CASES };

static void pcs_change(int kind) {
    static const float moved[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 16, 0, 0 };
    switch (kind) {
        case PCS_WORLD:      matrix(0x3A, 0x3B, moved, 12); break;
        case PCS_VIEW:       matrix(0x3C, 0x3D, moved, 12); break;
        case PCS_CENTRE:
        case PCS_CENTRE_CUT: W(0x45, f24(2064.0f)); break;
        case PCS_OFFSET:     W(0x4C, 2032u << 4); break;
        case PCS_TEXSCALE:   W(0x48, f24(0.5f)); W(0x49, f24(0.5f)); break;
        case PCS_FORMAT:     W(0x12, 3u | (4u << 2) | (3u << 7)); break;
        case PCS_SMOOTH:     W(0x50, 1u); break;
        case PCS_TO_THROUGH: W(0x12, AAL_VT | (1u << 23)); break;
        case PCS_TO_TRANSFORM:
        case PCS_TO_TRANSFORM_CUT: W(0x12, AAL_VT); break;
        default: break;
    }
}

/* A line strip that a type 7 goes on with starts where the first PRIM's last line ended, on the grid a PSP puts
 * that end on (project_line_cvtx, #5777), also when the vertex lies between two pixels: the picture is the
 * one of a single PRIM. MUTANT: keep the vertex where project_cvtx puts it -- lines differ. */
static void test_ge_prim_continue_between_pixels(void) {
    static uint32_t whole[96][240];
    unsigned differ = 0, drawn = 0;
    s_aal_transform = 1;
    for (int k = 0; k < 40; k++)
        for (int split = 0; split < 2; split++) {
            aal_fill(aal_black, 96);
            aal_begin(0);
            const uint32_t at = s_wide_vc;
            aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 12.0f, 20.0f);
            aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 60.0f + 0.043f * (float)k, 30.0f + 0.11f * (float)k);
            aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 230.0f, 33.0f + 0.13f * (float)k);
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (2u << 16) | (split ? 2u : 3u));
            if (split) W(0x04, (7u << 16) | 1u);
            aal_end("prim_continue[between-pixels]");
            for (int y = 0; y < 96; y++)
                for (int x = 0; x < 240; x++) {
                    if (!split) { whole[y][x] = aal_px(x, y); drawn += whole[y][x] != 0u; }
                    else differ += aal_px(x, y) != whole[y][x];
                }
        }
    s_aal_transform = 0;
    if (differ) fprintf(stderr, "prim_continue[between-pixels]: %u pixels differ\n", differ);
    expect(drawn > 8000u && differ == 0u, "prim_continue[between-pixels]",
           "a continued line does not start where the line before it ended");
}

/* A vertex with a projected coordinate (texture map mode 1, #5673) that a type 7 goes on with in through mode takes
 * the texel it showed: s and t over its q. The picture is that of one through-mode PRIM with those texels. What a PSP
 * does there is not measured: it is this renderer's choice, kept by this test. */
static void test_ge_prim_continue_projected(void) {
    static const float tgen[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0.5f };   /* s = u, t = v, q = 1/2 */
    static const float pos[3][2] = { { 10.0f, 5.0f }, { 150.0f, 8.0f }, { 30.0f, 90.0f } };
    static const float texel[3][2] = { { 200.0f, 60.0f }, { 20.0f, 300.0f }, { 400.0f, 130.0f } };
    static uint32_t whole[96][160];
    unsigned differ = 0, drawn = 0;
    aal_textures();
    for (int split = 0; split < 2; split++) {
        aal_fill(aal_black, 96);
        s_aal_transform = split;
        aal_begin(0);
        aal_texture(AAL_COORD, 9u, 9u, 0u, 0x003u);
        W(0xC0, 1u | (1u << 8));
        matrix(0x40, 0x41, tgen, 12);
        const uint32_t at = s_wide_vc;
        for (int i = 0; i < 3; i++) {
            const float over = split && !i ? 0.5f / 512.0f : 1.0f;        /* the kept one: normalized, times q */
            aal_vtx(0xFFFFFFFFu, texel[i][0] * over, texel[i][1] * over, pos[i][0], pos[i][1]);
        }
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (3u << 16) | (split ? 1u : 3u));
        if (split) { W(0x12, AAL_VT | (1u << 23)); W(0x04, (7u << 16) | 2u); }
        W(0xC0, 0u);
        aal_end("prim_continue[projected-to-through]");
        for (int y = 0; y < 96; y++)
            for (int x = 0; x < 160; x++) {
                if (!split) { whole[y][x] = aal_px(x, y); drawn += whole[y][x] != 0u; }
                else differ += aal_px(x, y) != whole[y][x];
            }
    }
    s_aal_transform = 0;
    if (differ) fprintf(stderr, "prim_continue[projected-to-through]: %u of %u pixels differ\n", differ, drawn);
    expect(drawn > 4000u && differ == 0u, "prim_continue[projected-to-through]",
           "a kept projected vertex does not take the texel it showed");
}

static void test_ge_prim_continue_state(void) {
    static const char *const names[PCS_CASES] = {
        "world", "view", "viewport-centre", "offset", "texture-scale", "vertex-format", "flat-to-smooth",
        "to-through", "to-transform", "list-end", "viewport-centre-cut", "to-transform-cut",
    };
    static const struct { const char *name; uint32_t type; int n, first; } prims[] = {
        {"strip", 4u, 6, 4}, {"fan", 5u, 6, 4}, {"line-strip", 2u, 4, 2}, {"sprite", 6u, 2, 1}, {"triangles", 3u, 6, 4},
        {"strip-of-1", 4u, 6, 1},
    };
    static const uint32_t colours[6] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFF00FFFFu, 0xFFFF00FFu, 0xFFFFFF00u };
    static const uint16_t colours565[6] = { 0x001Fu, 0x07E0u, 0xF800u, 0x07FFu, 0xF81Fu, 0xFFE0u };
    static uint32_t whole[96][160];
    aal_textures();
    s_aal_transform = 1;
    for (int kind = 0; kind < PCS_CASES; kind++)
        for (size_t k = 0; k < sizeof prims / sizeof prims[0]; k++) {
            const int n = prims[k].n, first = prims[k].first;
            const int cut = kind == PCS_CENTRE_CUT || kind == PCS_TO_TRANSFORM_CUT;
            const int from_through = kind == PCS_TO_TRANSFORM || kind == PCS_TO_TRANSFORM_CUT;
            if (cut && prims[k].type == 6u) continue;                 /* a sprite is dropped whole */
            char name[96];
            snprintf(name, sizeof name, "prim_continue[%s-after-%s]", prims[k].name, names[kind]);
            unsigned drawn = 0;
            for (int split = 0; split < 2; split++) {
                aal_fill(aal_black, 96);
                aal_begin(0);
                if (kind == PCS_TEXSCALE) {
                    aal_texture(AAL_COORD, 9u, 9u, 0u, 0x003u);
                    W(0x48, f24(1.0f)); W(0x49, f24(1.0f));
                }
                if (kind == PCS_SMOOTH) W(0x50, 0u);
                if (split && from_through) W(0x12, AAL_VT | (1u << 23));
                const uint32_t at = s_wide_vc;
                for (int i = 0; i < n; i++) {
                    const int late = i >= first;
                    const int moves = kind <= PCS_OFFSET || kind == PCS_CENTRE_CUT;
                    const float shift = !split && late && moves ? 16.0f : 0.0f;
                    const float x = prims[k].type == 5u && i ? 70.0f + 40.0f * cosf(0.9f * (float)i) : 20.0f + 14.0f * (float)i;
                    const float y = prims[k].type == 5u && i ? 45.0f + 40.0f * sinf(0.9f * (float)i) : i & 1 ? 80.0f : 10.0f + 3.0f * (float)i;
                    const float uv = split && late && kind == PCS_TEXSCALE ? 2.0f : 1.0f;
                    const uint32_t v = s_wide_vc;
                    aal_vtx(colours[i], uv * (float)i / 16.0f, uv * (float)(i + 1) / 32.0f, x + shift, y);
                    if (cut && late) { const float z = -2.0f; memcpy(SR_HOST(v + 20u), &z, 4); }
                    if (split && late && kind == PCS_FORMAT) memcpy(SR_HOST(v + 8u), &colours565[i], 2);
                }
                if (!split) {
                    W(0x01, at & 0x00FFFFFFu);
                    W(0x04, (prims[k].type << 16) | (uint32_t)n);
                } else {
                    W(0x01, at & 0x00FFFFFFu);
                    W(0x04, (prims[k].type << 16) | (uint32_t)first);
                    if (kind == PCS_LIST_END) {                       /* and its vertices are gone by then */
                        W(0x0F, 0u); W(0x0C, 0u);
                        expect(ge_run_list(LIST_WIDE, 0) == 0, name, "the first list did not reach END");
                        memset(SR_HOST(at), 0, (size_t)first * 24u);
                        s_pc = LIST_WIDE;
                    } else {
                        pcs_change(kind);
                    }
                    W(0x04, (7u << 16) | (uint32_t)(n - first));
                }
                aal_end(name);
                for (int y = 0; y < 96; y++)
                    for (int x = 0; x < 160; x++) {
                        if (!split) {
                            whole[y][x] = aal_px(x, y);
                            drawn += whole[y][x] != 0u;
                        } else if (aal_px(x, y) != whole[y][x]) {
                            fprintf(stderr, "%s: pixel (%d,%d) reads %06x, want %06x\n", name, x, y, aal_px(x, y),
                                    whole[y][x]);
                            expect(0, name, "the earlier vertices did not stay as they were transformed");
                            y = 96;
                            break;
                        }
                    }
            }
            expect(drawn >= 20u, name, "vacuous: the PRIM draws nothing");
        }
    s_aal_transform = 0;
}

/* #5776, PSP-3000 6.61, boot 452 (ge-exact-prims, nx-*). Compare a strip split at
 * column 32 with one drawn whole. Only fog-col uses the new colour for the reference.
 * The PSP drew them in transform mode; through mode follows the same rule here. */
static void test_ge_prim_continue_strip(int transform) {
    static const struct { const char *name; uint32_t cmd, before, after; } cases[] = {
        { "to-flat",   0x50, 1, 0 }, { "to-smooth", 0x50, 0, 1 },
        { "fog-on",    0x1F, 0, 1 }, { "fog-off",   0x1F, 1, 0 },
        { "tex-on",    0x1E, 0, 1 }, { "tex-off",   0x1E, 1, 0 },
        { "lit-amb",   0x5C, 0x80, 0xFF }, { "fog-col", 0xCF, 0x00FF00, 0xFF0000 },
    };
    s_aal_transform = transform;
    aal_textures();
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const uint32_t cmd = cases[k].cmd, after = cases[k].after;
        if (!transform && cmd != 0x50 && cmd != 0x1E) continue;   /* no light and no fog there */
        char name[48];
        snprintf(name, sizeof name, "prim_continue_strip[%s-%s]", cases[k].name, transform ? "transform" : "through");
        uint32_t whole[16][64];
        for (int split = 0; split < 2; split++) {
            aal_fill(aal_black, 16);
            aal_begin(0);
            if (cmd == 0x1E) aal_texture(AAL_COORD, 9u, 9u, 0u, 3u);
            if (cmd == 0x1F || cmd == 0xCF) {
                W(0x1F, 1); W(0xCD, 0); W(0xCE, f24(1.0f)); W(0xCF, 0x00FF00);
            }
            if (cmd == 0x5C) {
                W(0x17, 1); W(0x53, 0); W(0x54, 0); W(0x55, 0xFFFFFF);
                W(0x58, 0xFF); W(0x5D, 0xFF);
            }
            W(cmd, !split && cmd == 0xCF ? after : cases[k].before);
            for (int i = 0; i < 6; i++) {
                const float x = (float)(i / 2) * 32.0f;
                aal_vtx(i & 1 ? 0xFF0000FFu : 0xFFFFFFFFu, transform ? x / 512.0f : x, 0, x, i & 1 ? 16.0f : 0);
            }
            prim(4, split ? 4 : 6, WIDE_VERTS);
            if (split) {
                W(cmd, after);
                W(0x04, (7u << 16) | 2u);
            }
            W(0x0F, 0); W(0x0C, 0);
            expect(ge_run_list(LIST_WIDE, 0) == 0, name, "list did not reach END");
            if (!split) {
                for (int y = 0; y < 16; y++)
                    for (int x = 0; x < 64; x++) whole[y][x] = aal_px(x, y);
                expect(whole[8][47] != 0, name, "the reference strip is empty");
            }
        }
        const GeState *g = ge_state_ptr();
        if (cmd == 0x50) expect(g->shade_gouraud == (int)after, name, "shade mode not restored");
        if (cmd == 0x1F) expect(g->fog_enable == (int)after, name, "fog enable not restored");
        if (cmd == 0x1E) expect(g->tex_enable == (int)after, name, "texture enable not restored");
        if (cmd == 0x5C) {
            expect((aal_px(32, 8) & 255u) == 129 && (aal_px(47, 8) & 255u) == 189 &&
                   (aal_px(63, 8) & 255u) == 253, name, "wrong red ramp across the new half");
            continue;
        }
        unsigned differ = 0;
        for (int y = 0; y < 16; y++)
            for (int x = cmd == 0xCF ? 32 : 0; x < 64; x++) {
                const int held = cmd == 0x1E && !after && x >= 32;
                differ += aal_px(x, y) != whole[y][held ? 32 : x];
            }
        expect(!differ, name, "continued strip differs from the PSP result");
    }
    s_aal_transform = 0;
}

/* A primitive the backend's GPU T&L drew leaves its last vertices too, and the type 7 after it does not
 * go to the GPU T&L, which knows only the command's own vertices. */
static unsigned s_pct_tnl, s_pct_tris;
static GeVtx s_pct_tri[4][3];
static int pct_hook_tnl(const GeTnlPrim *p) { (void)p; s_pct_tnl++; return 1; }
static int pct_hook_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)persp;
    if (s_pct_tris < 4u) { s_pct_tri[s_pct_tris][0] = *a; s_pct_tri[s_pct_tris][1] = *b; s_pct_tri[s_pct_tris][2] = *c; }
    s_pct_tris++;
    return 1;
}

static void test_ge_prim_continue_tnl(void) {
    const char *name = "prim_continue[gpu-transform]";
    const int was_on = ge_tnl_enabled();
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = pct_hook_tri; hooks.sprite = hook_sprite; hooks.line = hook_line; hooks.point = hook_point;
    hooks.flush = hook_flush; hooks.vram_dirty = hook_vram_dirty; hooks.tnl_prim = pct_hook_tnl;
    s_pct_tnl = s_pct_tris = 0;
    s_aal_transform = 1;
    aal_begin(0);
    const uint32_t at = s_wide_vc;
    for (int i = 0; i < 7; i++) aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 20.0f + 10.0f * (float)i, i & 1 ? 80.0f : 10.0f);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (4u << 16) | 4u);
    pcs_change(PCS_WORLD);
    W(0x47, f24(100.0f));                                         /* the viewport's depth centre */
    W(0x04, (7u << 16) | 3u);
    ge_tnl_set_enabled(1);
    ge_set_gpu_hooks(&hooks);
    aal_end(name);
    ge_set_gpu_hooks(NULL);
    ge_tnl_set_enabled(was_on);
    s_aal_transform = 0;
    if (s_pct_tnl != 1u || s_pct_tris != 3u) {
        fprintf(stderr, "%s: %u GPU T&L primitives and %u triangles, want 1 and 3\n", name, s_pct_tnl, s_pct_tris);
        expect(0, name, "the type 7 did not take the CPU transform");
        return;
    }
    const GeVtx *t = s_pct_tri[0];
    expect(t[0].x == 40.0f && t[1].x == 50.0f && t[2].x == 76.0f &&
           t[0].z == 0.0f && t[1].z == 0.0f && t[2].z == 100.0f, name, "the kept vertices are not where they were drawn");
}

/* #5668: which way a sprite's texture lies, by the corners its two vertices name. Texels 1 to 4 are a
 * 2x2 picture, row by row; each row below is one 2x2 sprite from its first vertex, texel (0, 0), to its
 * second, texel (2, 2), as a PSP drew it (pspautotests gpu/textures/rotate.expected, the same in through
 * and transform mode): from the top right or the bottom left corner the picture is turned by 90 degrees. */
static void test_ge_sprite_corner_orders(void) {
    static const struct { const char *name; float x0, y0, x1, y1; uint32_t want[4]; } cases[] = {
        {"top-left", 0.0f, 0.0f, 2.0f, 2.0f, {0x0100FFu, 0x02FF00u, 0x03FF00u, 0x0400FFu}},
        {"top-right", 2.0f, 0.0f, 0.0f, 2.0f, {0x03FF00u, 0x0100FFu, 0x0400FFu, 0x02FF00u}},
        {"bottom-left", 0.0f, 2.0f, 2.0f, 0.0f, {0x02FF00u, 0x0400FFu, 0x0100FFu, 0x03FF00u}},
        {"bottom-right", 2.0f, 2.0f, 0.0f, 0.0f, {0x0400FFu, 0x03FF00u, 0x02FF00u, 0x0100FFu}},
    };
    static const uint32_t tex[16] = { 0x0100FFu, 0x02FF00u, 0u, 0u, 0x03FF00u, 0x0400FFu };
    memcpy(SR_HOST(AAL_WHITE), tex, sizeof tex);
    for (int transform = 0; transform < 2; transform++) {
        s_aal_transform = transform;
        const float uv = transform ? 0.5f : 2.0f;                     /* TEXSCALE 1 over a 4x4 texture */
        for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
            char name[64];
            snprintf(name, sizeof name, "sprite_corners[%s-%s]", cases[k].name, transform ? "transform" : "through");
            aal_fill(aal_black, 32);
            aal_begin(0);
            aal_texture(AAL_WHITE, 2u, 2u, 0u, 0x003u);
            const uint32_t at = s_wide_vc;
            aal_vtx(0xFFFFFFFFu, 0.0f, 0.0f, 20.0f + cases[k].x0, 10.0f + cases[k].y0);
            aal_vtx(0xFFFFFFFFu, uv, uv, 20.0f + cases[k].x1, 10.0f + cases[k].y1);
            W(0x01, at & 0x00FFFFFFu);
            W(0x04, (6u << 16) | 2u);
            aal_end(name);
            for (int i = 0; i < 4; i++) {
                const uint32_t got = aal_px(20 + (i & 1), 10 + (i >> 1)) & 0x00FFFFFFu;
                if (got != cases[k].want[i]) {
                    fprintf(stderr, "%s: pixel (%d,%d) reads %06x, recorded %06x\n", name, i & 1, i >> 1, got,
                            cases[k].want[i]);
                    expect(0, name, "the texture does not lie as a PSP lays it");
                    break;
                }
            }
        }
    }
    s_aal_transform = 0;
}

/* PSP-3000 6.61, boot 452, ge-exact-prims (#3249). Each row has one point and a four-pixel line: every choice of
 * CLEAR's three bits, then all three under a pixel mask. The last row draws with antialiasing on. That is not measured:
 * clear mode leaves it off here, so the line keeps its own alpha. */
static void test_ge_clear_prims(void) {
    static const struct { unsigned bits; uint32_t rgba; } cases[] = {
        {0, 0x33204060u}, {0x100, 0x3380C0A0u}, {0x200, 0x5A204060u}, {0x300, 0x5A80C0A0u},
        {0x400, 0x33204060u}, {0x500, 0x3380C0A0u}, {0x600, 0x5A204060u}, {0x700, 0x5A80C0A0u},
        {0x700, 0x5380C060u}, {0x700, 0x5A80C0A0u},
    };
    aal_begin(0);
    W(0x12, (7u << 2) | (2u << 7) | (1u << 23));
    uint32_t at = WIDE_VERTS;
    uint32_t v = depth_test_vertex(at, 0, 0, 0x1234, 0x33204060u);
    v = depth_test_vertex(v, 8, 16, 0x1234, 0x33204060u);
    W(0xD3, 0x701);
    prim(6, 2, at);
    aal_texture(AAL_WHITE, 4, 4, 0, 3);
    W(0x21, 1); W(0x28, 1); W(0xE6, 0); W(0xE7, 1);
    W(0x22, 1); W(0x23, 1); W(0x24, 1); W(0x27, 1);
    W(0xDB, 0); W(0xDE, 0); W(0xDC, 0); W(0xDD, 1); W(0xD8, 0);   /* never, zero stencil on fail */
    for (unsigned y = 0; y < sizeof cases / sizeof cases[0]; y++) {
        W(0xE8, y == 8 ? 0xFF : 0); W(0xE9, y == 8 ? 0x0F : 0);
        W(0x25, y == 9);
        W(0xD3, cases[y].bits | 1u);
        at = v;
        v = depth_test_vertex(v, 1, y, 0x5678, 0x5A80C0A0u);
        prim(0, 1, at);
        at = v;
        v = depth_test_vertex(v, 3, y, 0x5678, 0x5A80C0A0u);
        v = depth_test_vertex(v, 7, y, 0x5678, 0x5A80C0A0u);
        prim(1, 2, at);
    }
    W(0x25, 0); W(0xD3, 0x301);
    at = v;
    v = depth_test_vertex(v, 8, 0, 0, 0);
    v = depth_test_vertex(v, 12, 0, 0, 0x7F7F7F7Fu);
    prim(1, 2, at);
    at = v;
    v = depth_test_vertex(v, 8, 1, 0, 0);
    v = depth_test_vertex(v, 12, 1, 0, 0x7F7F7F7Fu);
    depth_test_vertex(v, 8, 5, 0, 0);
    prim(3, 3, at);
    W(0xD3, 0); W(0xE7, 0); W(0x23, 0); W(0x24, 0); W(0x27, 0); W(0x28, 0);
    aal_end("clear_prims");
    const uint16_t *z = ge_zbuf_ptr();
    for (unsigned y = 0; y < sizeof cases / sizeof cases[0]; y++)
        for (int x = 0; x < 8; x++) {
            const int hit = x == 1 || (x >= 3 && x < 7);
            expect(aal_px(x, y) == (hit ? cases[y].rgba : 0x33204060u), "clear_prims", "wrong colour or alpha");
            expect(z && z[y * 512 + x] == (hit && (cases[y].bits & 0x400) ? 0x5678 : 0x1234),
                   "clear_prims", "wrong depth");
        }
    /* A line pixel at 111.125 and a triangle's at 47.625, cut to whole steps as outside clear mode
     * (PSP-GE-EXACT-006). In clear mode boot 452 gives the two corners, not the rounding. */
    expect(aal_px(11, 0) == 0x6F6F6F6Fu && aal_px(9, 1) == 0x2F2F2F2Fu, "clear_prims", "wrong smooth colour");
}

/* #2808. Rules of the patch code that the public recordings do not tell apart. */
static void test_patch_points_and_colours(void) {
    /* Points of two patches, one above the other, added up: the row they share is drawn once. */
    s_aal_transform = 0;
    for (int spline = 0; spline < 2; spline++) {
        aal_begin(0);
        aal_fill(aal_black, 64);
        W(0x21, 1u); W(0xE0, 0xFFFFFFu); W(0xE1, 0xFFFFFFu);
        W(0xDF, 0xAAu);
        const uint32_t at = s_wide_vc;
        const int rows = spline ? 5 : 7;
        for (int j = 0; j < rows; j++)
            for (int i = 0; i < 4; i++) aal_vtx(0xFF101010u, 0, 0, 10.0f + 10.0f * i, 4.0f + 6.0f * j);
        W(0x36, 0x0202u); W(0x37, 2u); W(0x01, at & 0x00FFFFFFu);
        W(spline ? 0x06 : 0x05, (spline ? 15u << 16 : 0u) | (uint32_t)rows << 8 | 4u);
        aal_end("patch points");
        unsigned drawn = 0, wrong = 0;
        for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
            const uint32_t got = aal_px(x, y) & 0xFFFFFFu;
            drawn += got != 0; wrong += got != 0 && got != 0x101010u;
        }
        expect(drawn == 15 && !wrong, "patch points", "a shared point is drawn twice, or one is missing");
    }
    /* Colours round up, so a sum of weights a hair above 1 must not raise a constant one. */
    for (int div = 3; div < 32; div += 4) {
        aal_begin(0);
        aal_fill(aal_black, 64);
        const uint32_t at = s_wide_vc;
        for (int j = 0; j < 4; j++)
            for (int i = 0; i < 4; i++) aal_vtx(0xFF64C864u, 0, 0, 10.0f * i, 10.0f * j);
        W(0x36, (uint32_t)(div << 8 | div)); W(0x37, 0u); W(0x01, at & 0x00FFFFFFu);
        W(0x05, 0x0404u);
        aal_end("patch colour");
        unsigned wrong = 0;
        for (int y = 0; y < 30; y++) for (int x = 0; x < 30; x++) wrong += (aal_px(x, y) & 0xFFFFFFu) != 0x64C864u;
        expect(!wrong, "patch colour", "a constant colour changes across a patch");
    }
}

/* PSP-3000 6.61, ge-texel-edges (#6244). At pixels 1 and 10 of 12,
 * 8 texels land on 1 and 7. Keep one axis on those ties when moving the other.
 * Set the unused linear filter so the sampled texel still has a number.
 * A drawing region that starts at column 4 moves a plain picture there and changes none of its
 * texels: a PSP-3000 drew both the same (#6244, region start x = 4). */
static void test_picture_unchanged(void) {
    enum { PLAIN, REGION, MAG, MINIFY, MIP, X, Y, U, V, TURN, SKEW_X, SKEW_Y, SKEW_U, SKEW_V, FLAT_U, FLAT_V };
    static const char *const names[] = {
        "plain", "region", "mag", "min", "mip", "x", "y", "u", "v", "turn", "skew-x", "skew-y", "skew-u", "skew-v",
        "flat-u", "flat-v"
    };
    uint32_t plain[64 * 32];
    /* Through lists always supply rw = 1. Exercise the guard at its own boundary. */
    GeState g = {0};
    GeVtx a = { .rw = 1 }, b = a, c = a;
    b.x = c.y = 12;
    b.u = c.v = 8;
    c.rw = 0.5f;
    const int accepted = ge_picture_triangle(&g, &a, &b, &c) || ge_picture_triangle(&g, &b, &c, &a) ||
                         ge_picture_triangle(&g, &c, &a, &b);
    s_aal_transform = 0;
    expect(!accepted, "picture unchanged", "accepted rw = 0.5");
    /* Bottom edge, positive winding. Move only the top corner. */
    for (int x = -1; x <= 1; x++) {
        const GeTriGrid grid = ge_tri_grid(x, 0, 12, 12, 0, 12, 144);
        expect(grid.first == (x <= 0 ? 0 : 2), "triangle edges", "wrong long edge origin");
    }
    g.tex_enable = 1;
    c.rw = 1;
    float *coords[] = { &a.x, &a.y, &a.u, &a.v };
    for (unsigned i = 0; i < 4; i++) {
        *coords[i] = 0.125f;
        expect(!ge_picture_triangle(&g, &a, &b, &c), "triangle edges", "accepted an eighth");
        /* Only a corner's place is refused at a half: a texel coordinate may have one. */
        *coords[i] = 0.5f;
        expect(ge_picture_triangle(&g, &a, &b, &c) == (i >= 2), "triangle edges", "wrong answer at a half");
        *coords[i] = 0;
    }
    /* Test the active filter and the level-zero boundary on each path. */
    const GeVtx end = { .x = 12, .y = 12, .u = 8, .v = 8, .rw = 1 };
    for (int q = 0; q < 4; q++) {
        GeVtx from = a, to = end;
        from.x += q * 0.25f;
        to.x += q * 0.25f;
        const GeSprite picture = ge_sprite_prepare(&from, &to, 0);
        expect(ge_sprite_edges(&g, &picture) == (q != 2), "sprite edges",
               "a half is not measured, a quarter is");
        GeSpriteStep step[2];
        expect(ge_sprite_steps(&g, &picture, 0, step) &&
               (step[1].first + step[1].delta) / step[1].span * step[1].unit == (q == 2 ? 16 : 0),
               "sprite edges", "a half on X must also leave Y on the centre rule");
    }
    static const struct { unsigned filter, mode; float bias; int want; } filters[] = {
        { 1, 0, 0, 1 }, { 0x100, 0, 0, 0 }, { 4, 0, 0, 1 }, { 4, 1, 0, 1 },
        { 4, 1, 0.4375f, 1 }, { 4, 1, 0.5f, 0 }, { 6, 1, 0.0625f, 0 }, { 4, 2, 0, 0 },
        { 4, 0, 0.5f, 1 }, { 4, 0, 1.25f, 0 }, { 5, 1, 0.0625f, 0 }, { 0x104, 1, 0.0625f, 1 },
    };
    for (unsigned i = 0; i < sizeof filters / sizeof filters[0]; i++) {
        g.tex_filter = filters[i].filter;
        g.tex_max_level = 1;
        g.tex_level_mode = filters[i].mode;
        g.tex_lod_bias = filters[i].bias;
        const GeSprite picture = ge_sprite_prepare(&a, &end, 0);
        expect(ge_sprite_edges(&g, &picture) == filters[i].want, "sprite edges", "wrong filter or level");
        expect(ge_picture_triangle(&g, &a, &b, &end) == filters[i].want, "triangle edges", "wrong filter or level");
    }
    for (int k = PLAIN; k <= FLAT_V; k++) {
        const int t = k == MAG ? 16 : 8;
        const unsigned filter = k == MAG ? 0x100 : k == MINIFY ? 1 : k == MIP ? 4 : 0;
        aal_begin(0);
        memset(SR_HOST(AAL_FB), 0, 64 * 32 * 4);
        aal_texture(AAL_COORD, 9, 9, filter, 3);
        W(0x9D, 0x040040); W(0xD5, (31 << 10) | 63); W(0x15, k == REGION ? 4 : 0);
        W(0xA1, AAL_COORD & 0xFFFFFFu); W(0xA9, 0x090200); W(0xB9, 0x808);
        W(0xC2, k == MIP ? 1 << 16 : 0); W(0xC8, 1);
        for (int mirror = 0; mirror < 2; mirror++) {
            const uint32_t at = s_wide_vc;
            for (int i = 0; i < 4; i++) {
                const int r = i & 1, d = i >> 1;
                const float x = 8 + 24 * mirror + 12 * r + (k == X ? 0.25f : k == SKEW_X ? d : 0);
                const float y = 8 + 12 * d + (k == Y ? 0.25f : k == SKEW_Y ? r : 0);
                const int col = mirror ^ (k == TURN ? d : r), row = mirror ^ (k == TURN ? 1 - r : d);
                const float u = 32 + (k == FLAT_U ? 0 : t * col) + (k == U ? 0.25f : k == SKEW_U ? d : 0);
                const float v = 32 + (k == FLAT_V ? 0 : t * row) + (k == V ? 0.25f : k == SKEW_V ? r : 0);
                aal_vtx(0, u, v, x, y);
            }
            prim(4, 4, at);
        }
        aal_end("picture unchanged");
        if (k == PLAIN) memcpy(plain, SR_HOST(AAL_FB), sizeof plain);
        if (k == REGION) {
            unsigned wrong = 0;
            for (int i = 0; i < 64 * 32; i++) wrong += i % 64 < 60 && MEM_R32(AAL_FB + 4 * i) != plain[i + 4];
            expect(!wrong, "picture unchanged", "a region start changes a picture's texels");
        }
        if (k < MAG) continue;
        for (int mirror = 0; mirror < 2; mirror++) for (int j = 0; j < 2; j++) {
            const int x = 9 + 24 * mirror + 9 * j, y = 9 + 9 * j;
            const unsigned n = 32 + (mirror ^ j ? 7 : 1) * (t / 8);
            /* The lower triangle steps up from the bottom left, or left from the top right for skew-y. */
            const unsigned across = n - !mirror, down = n - (mirror ^ !j);
            const unsigned u = k == FLAT_U ? 32 : k == TURN ? down : k == U || k == SKEW_U ? n :
                               k == SKEW_Y ? down : across;
            const unsigned v = k == FLAT_V ? 32 : k == TURN ? 72 - n - mirror : k == V || k == SKEW_V ? n :
                               k == Y || k == SKEW_Y ? across : down;
            const uint32_t got = MEM_R32(AAL_FB + (64 * y + x) * 4) & 0xFFFFFFu;
            if (got != (u | (v << 8))) {
                fprintf(stderr, "picture unchanged %s (%d,%d): %06x want (%u,%u)\n", names[k], x, y, got, u, v);
                expect(0, "picture unchanged", "wrong texel");
            }
        }
    }
}

/* PSP-3000 6.61, boot 452, ge-exact-prims (#6088). Read both axes, including turned sprites. */
static void test_ge_texel_borders(void) {
    static const struct { int texels, width, forward[30], mirror[30]; } cases[] = {
        {20, 30, {0,0,1,2,2,3,4,4,5,6,6,7,8,8,9,10,10,11,12,12,13,14,14,15,16,16,17,18,18,19},
                 {19,19,18,17,17,16,15,15,14,13,13,12,11,11,10,9,9,8,7,7,6,5,5,4,3,3,2,1,1,0}},
        {4, 6, {0,0,1,2,2,3}, {3,3,2,1,1,0}},
        {8, 12, {0,0,1,2,2,3,4,4,5,6,6,7}, {7,7,6,5,5,4,3,3,2,1,1,0}},
        {16, 12, {0,1,3,4,5,7,8,9,11,12,13,15}, {15,14,12,11,10,8,7,6,4,3,2,0}},
        {12, 14, {0,1,2,2,3,4,5,6,7,8,8,9,10,11}, {11,10,9,9,8,7,6,5,4,3,3,2,1,0}},
        {8, 4, {1,3,5,7}, {7,5,3,1}},
    };
    aal_textures();
    test_picture_unchanged();
    test_patch_points_and_colours();
    for (int mode = 0; mode < 8; mode++) {
        s_aal_transform = mode & 1;
        const int turn = mode & 2, back = mode & 4;
        const float scale = s_aal_transform ? 1.0f / 512.0f : 1.0f;
        for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; k++) {
            const int w = cases[k].width, t = cases[k].texels;
            aal_begin(0);
            aal_texture(AAL_COORD, 9, 9, 0, 3);
            aal_vtx(0, 7 * scale, (7 + t) * scale, 100 + (back ? w : 0), 10 + (turn ? w : 0));
            aal_vtx(0, (7 + t) * scale, 7 * scale, 100 + (back ? 0 : w), 10 + (turn ? 0 : w));
            prim(6, 2, WIDE_VERTS);
            aal_end("sprite_borders");
            for (int i = 0; i < w; i++) {
                const int j = w - 1 - i, turned = !!turn != !!back;
                const unsigned u = 7 + (turn ? cases[k].mirror : cases[k].forward)[turned ? j : i];
                const unsigned v = 7 + (back ? cases[k].forward : cases[k].mirror)[turned ? i : j];
                if ((aal_px(100 + i, 10 + j) & 0xFFFFu) != (u | (v << 8))) {
                    fprintf(stderr, "sprite_borders: mode %d, %d on %d, pixel %d wants (%u,%u)\n", mode, t, w, i, u, v);
                    expect(0, "sprite_borders", "wrong texel");
                    break;
                }
            }

            /* Apply the PSP-GE-EXACT-008 rule to both axes of a square.
             * The lower triangle starts v at the bottom left, counting back up. */
            aal_begin(0);
            aal_texture(AAL_COORD, 9, 9, 0, 3);
            for (int i = 0; i < 4; i++) {
                const int corner = back ? 3 - i : i;
                const int x = corner & 1, y = corner >> 1;
                aal_vtx(0, (7 + (turn ? 1 - x : x) * t) * scale, (7 + (back ? y : 1 - y) * t) * scale,
                        100 + x * w, 10 + y * w);
            }
            prim(4, 4, WIDE_VERTS);
            aal_end("triangle_borders");
            for (int i = 0; i < w; i++) {
                const int lower = i >= w / 2;
                const unsigned u = 7 + (turn ? cases[k].mirror : cases[k].forward)[i];
                const int *rows = (!!back != lower) ? cases[k].forward : cases[k].mirror;
                const unsigned v = 7 + rows[lower ? w - 1 - i : i];
                if ((aal_px(100 + i, 10 + i) & 0xFFFFu) != (u | (v << 8))) {
                    fprintf(stderr, "triangle_borders: mode %d, %d on %d, pixel %d wants (%u,%u)\n", mode, t, w, i, u, v);
                    expect(0, "triangle_borders", "wrong texel");
                    break;
                }
            }
        }
    }
    s_aal_transform = 0;
    /* Synthetic: far beyond the measured sizes the texel under a centre is still the exact one, at 200003 / 200001 and at
     * -16777216 + 3 * 33554429 / 4 = 8388605.75. */
    static const struct { float x0, x1, u0, u1; int x; unsigned u; } wide[] = {
        {-100001, 100000, 0, 2, 0, 1}, {0, 2, -16777216, 16777213, 1, 8388605u % 512u},
    };
    for (unsigned k = 0; k < sizeof wide / sizeof wide[0]; k++) {
        aal_begin(0);
        aal_texture(AAL_COORD, 9, 9, 0, 3);
        W(0xC7, 0);   /* repeat */
        aal_vtx(0, wide[k].u0, 0, wide[k].x0, 10);
        aal_vtx(0, wide[k].u1, 1, wide[k].x1, 11);
        prim(6, 2, WIDE_VERTS);
        aal_end("sprite_borders");
        const uint32_t c = aal_px(wide[k].x, 10);
        const unsigned u = (c & 0xFFu) | (c >> 16 & 1u) << 8;
        if (u != wide[k].u) {
            fprintf(stderr, "sprite_borders: wide case %u reads texel %u, wants %u\n", k, u, wide[k].u);
            expect(0, "sprite_borders", "wrong texel far from the edge");
        }
    }
}

static void test_ge_aa_lines(void) {
    ge_wide_set_wing(0);
    aal_textures();
    test_ge_aa_lines_mode(0);
    test_ge_aa_lines_mode(1);
    s_aal_transform = 0;
    test_ge_line_pixels();

    /* alpha 80 along y = 12.3125 and 128 on a 45-degree line through pixel centres */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_alpha_readout();
    aal_line(0xFFFFFFFFu, 100.0f, 12.3125f, 116.0f, 12.3125f);
    aal_line(0xFFFFFFFFu, 150.5f, 20.5f, 160.5f, 30.5f);
    aal_end("aa_line[alpha-flat]");
    for (int x = 100; x < 116; x++)
        if ((aal_px(x, 12) & 0xFFu) != 80u) {
            fprintf(stderr, "aa_line[alpha-flat]: pixel (%d,12) alpha %u, measured 80\n", x, aal_px(x, 12) & 0xFFu);
            expect(0, "aa_line[alpha-flat]", "a coverage alpha is not the measured one");
            break;
        }
    for (int i = 0; i < 10; i++)
        if ((aal_px(150 + i, 20 + i) & 0xFFu) != 128u) {
            fprintf(stderr, "aa_line[alpha-diagonal]: pixel (%d,%d) alpha %u, measured 128\n", 150 + i, 20 + i,
                    aal_px(150 + i, 20 + i) & 0xFFu);
            expect(0, "aa_line[alpha-diagonal]", "a coverage alpha is not the measured one");
            break;
        }

    /* texel on both sides of a horizontal line and on it: 0.1875 above the centres reads row - 1,
     * 0.25 below them row + 1, through them row - 1; a vertical line through centres column - 1 */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_texture(AAL_COORD, 9u, 9u, 0u, 0x103u);
    aal_line(0xFFFFFFFFu, 100.0f, 12.3125f, 116.0f, 12.3125f);
    aal_line(0xFFFFFFFFu, 100.0f, 30.75f, 116.0f, 30.75f);
    aal_line(0xFFFFFFFFu, 100.0f, 40.5f, 116.0f, 40.5f);
    aal_line(0xFFFFFFFFu, 200.5f, 50.0f, 200.5f, 66.0f);
    aal_end("aa_line[texel-sides]");
    static const struct { const char *what; int y, want_v; } rows[3] = {
        {"aa_line[texel-above]", 12, 11}, {"aa_line[texel-below]", 30, 31}, {"aa_line[texel-on-line]", 40, 39},
    };
    for (int k = 0; k < 3; k++)
        for (int x = 100; x < 116; x++) {
            const uint32_t c = aal_px(x, rows[k].y);
            if ((int)(c & 0xFFu) != x || (int)((c >> 8) & 0xFFu) != rows[k].want_v) {
                fprintf(stderr, "%s: pixel (%d,%d) read texel (%u,%u), want (%d,%d)\n", rows[k].what, x, rows[k].y,
                        c & 0xFFu, (c >> 8) & 0xFFu, x, rows[k].want_v);
                expect(0, rows[k].what, "a texel is not the measured one");
                break;
            }
        }
    for (int y = 50; y < 66; y++) {
        const uint32_t c = aal_px(200, y);
        if ((int)(c & 0xFFu) != 199 || (int)((c >> 8) & 0xFFu) != y) {
            fprintf(stderr, "aa_line[texel-on-line]: pixel (200,%d) read texel (%u,%u), want (199,%d)\n", y,
                    c & 0xFFu, (c >> 8) & 0xFFu, y);
            expect(0, "aa_line[texel-on-line]", "a texel is not the measured one");
            break;
        }
    }

    /* bilinear: v = (12 - 1) * 64 / 512 = 1.375 texels on the 64-row texture (B = 44), and the equal
     * mix of the four texels around (x - sign(d), y) on the 512x512 one, truncated */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_texture(AAL_ROWS, 9u, 6u, 0x101u, 0x103u);
    aal_line(0xFFFFFFFFu, 100.0f, 12.3125f, 116.0f, 12.3125f);
    aal_texture(AAL_COORD, 9u, 9u, 0x101u, 0x103u);
    aal_steep(0xFFFFFFFFu);
    aal_end("aa_line[texel-bilinear]");
    for (int x = 100; x < 116; x++)
        if (((aal_px(x, 12) >> 16) & 0xFFu) != 44u) {
            fprintf(stderr, "aa_line[texel-bilinear]: pixel (%d,12) read B %u, want 44 (v 1.375)\n", x,
                    (aal_px(x, 12) >> 16) & 0xFFu);
            expect(0, "aa_line[texel-bilinear]", "a bilinear texel is not the measured one");
            break;
        }
    for (int i = 0; i < AAL_NSTEEP; i++) {
        const AalPx *m = &k_aal_steep[i];
        const int u = m->x - (m->d < 0.0f ? -1 : 1);
        const uint32_t c = aal_px(m->x, m->y);
        const int want_r = (2 * (u - 1) + 2 * u) / 4, want_g = (2 * (m->y - 1) + 2 * m->y) / 4;
        if ((int)(c & 0xFFu) != want_r || (int)((c >> 8) & 0xFFu) != want_g) {
            fprintf(stderr, "aa_line[texel-bilinear]: pixel (%d,%d) read (%u,%u), want the mix (%d,%d)\n", m->x, m->y,
                    c & 0xFFu, (c >> 8) & 0xFFu, want_r, want_g);
            expect(0, "aa_line[texel-bilinear]", "a bilinear texel is not the measured one");
            break;
        }
    }

    /* the texture function after the coverage, on an opaque white texel */
    static const struct { const char *what; uint32_t tfunc; int want_r; } funcs[3] = {
        {"aa_line[replace-rgb]", 0x003u, -1}, {"aa_line[replace-rgba]", 0x103u, 255}, {"aa_line[replace-modulate]", 0x100u, -1},
    };
    for (int k = 0; k < 3; k++) {
        aal_fill(aal_black, 272);
        aal_begin(1);
        aal_alpha_readout();
        aal_texture(AAL_WHITE, 4u, 4u, 0u, funcs[k].tfunc);
        aal_steep(0xFFFFFFFFu);
        aal_end(funcs[k].what);
        aal_check_steep_alpha(funcs[k].what, funcs[k].want_r);
    }

    /* the game's state of #3325 on a target textured from itself */
    aal_fill(aal_pattern, 512);
    aal_begin(1);
    aal_texture(AAL_FB, 9u, 9u, 0u, 0x003u);
    W(0x21, 1u);
    W(0xDF, 2u | (3u << 4));                                      /* source alpha, 1 - source alpha */
    W(0x22, 1u);
    W(0xDB, 6u | (0xFFu << 16));                                  /* alpha test: greater than 0 */
    aal_steep(0xFFFFFFFFu);
    aal_end("aa_line[self-texture]");
    for (int i = 0; i < AAL_NSTEEP; i++) {
        const AalPx *m = &k_aal_steep[i];
        const uint32_t own = aal_pattern(m->x, m->y), nb = aal_pattern(m->x - (m->d < 0.0f ? -1 : 1), m->y);
        const uint32_t got = aal_px(m->x, m->y);
        for (int ch = 0; ch < 3; ch++) {
            const int o = (int)((own >> (8 * ch)) & 0xFFu), n = (int)((nb >> (8 * ch)) & 0xFFu);
            const int want = (m->alpha * n + (255 - m->alpha) * o) / 255;
            const int g = (int)((got >> (8 * ch)) & 0xFFu);
            if (g < want - 2 || g > want + 2) {
                fprintf(stderr, "aa_line[self-texture]: pixel (%d,%d) channel %d is %d, measured model %d\n",
                        m->x, m->y, ch, g, want);
                expect(0, "aa_line[self-texture]", "a pixel is not coverage * neighbour + (1 - coverage) * own");
                i = AAL_NSTEEP;
                break;
            }
        }
    }

    /* off: the vertex alpha (255) and the vertex texel (7, 3) */
    aal_fill(aal_black, 272);
    aal_begin(0);
    aal_alpha_readout();
    aal_steep(0xFFFFFFFFu);
    aal_end("aa_line[off]");
    for (int i = 0; i < AAL_NSTEEP; i++)
        if ((aal_px(k_aal_steep[i].x, k_aal_steep[i].y) & 0xFFu) != 255u) {
            expect(0, "aa_line[off]", "a line with antialiasing off did not keep its vertex alpha");
            break;
        }
    aal_fill(aal_black, 272);
    aal_begin(0);
    aal_texture(AAL_COORD, 9u, 9u, 0u, 0x103u);
    aal_line(0xFFFFFFFFu, 100.0f, 12.3125f, 116.0f, 12.3125f);
    aal_end("aa_line[off]");
    if ((aal_px(100, 12) & 0xFFFFu) != (7u | 3u << 8))
        expect(0, "aa_line[off]", "a line with antialiasing off did not sample its vertex texture coordinate");

    /* the steep line drawn from its other end: alpha and texel at rows 7 to 16 */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_alpha_readout();
    aal_line(0xFFFFFFFFu, 42.0625f, 17.8125f, 38.375f, 6.1875f);
    aal_end("aa_line[alpha-reverse]");
    for (int i = 0; i < AAL_NSTEEP; i++) {
        const AalPx *m = &k_aal_steep[i];
        const int r = (int)(aal_px(m->x, m->y) & 0xFFu);
        if (m->y < 7 || m->y > 16) continue;
        if (r != m->alpha) {
            fprintf(stderr, "aa_line[alpha-reverse]: pixel (%d,%d) d=%+.3f alpha %d, measured %d\n", m->x, m->y,
                    (double)m->d, r, m->alpha);
            expect(0, "aa_line[alpha-reverse]", "a coverage alpha is not the measured one");
            break;
        }
    }
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_texture(AAL_COORD, 9u, 9u, 0u, 0x103u);
    aal_line(0xFFFFFFFFu, 42.0625f, 17.8125f, 38.375f, 6.1875f);
    aal_end("aa_line[texel-reverse]");
    for (size_t i = 0; i < sizeof k_aal_steep_u / sizeof k_aal_steep_u[0]; i++) {
        const int x = k_aal_steep_u[i][0], y = k_aal_steep_u[i][1];
        int u, v;
        if (y < 7 || y > 16) continue;
        aal_coord_at(x, y, &u, &v);
        if (u != k_aal_steep_u[i][2] || v != y) {
            fprintf(stderr, "aa_line[texel-reverse]: pixel (%d,%d) read texel (%d,%d), measured (%d,%d)\n", x, y, u,
                    v, k_aal_steep_u[i][2], y);
            expect(0, "aa_line[texel-reverse]", "a texel is not the measured one");
            break;
        }
    }

    /* nearest on the 256x64 texture: u = (x - sign(d)) * 256 / 512, v = y * 64 / 512, truncated */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_texture(AAL_NARROW, 8u, 6u, 0u, 0x103u);
    aal_steep(0xFFFFFFFFu);
    aal_end("aa_line[texel-256]");
    for (int i = 0; i < AAL_NSTEEP; i++) {
        const AalPx *m = &k_aal_steep[i];
        const uint32_t c = aal_px(m->x, m->y);
        const int want_u = (m->x + aal_step(m->d)) / 2, want_v = m->y / 8;
        if ((int)(c & 0xFFu) != want_u || (int)((c >> 8) & 0xFFu) != want_v) {
            fprintf(stderr, "aa_line[texel-256]: pixel (%d,%d) read texel (%u,%u), want (%d,%d)\n", m->x, m->y,
                    c & 0xFFu, (c >> 8) & 0xFFu, want_u, want_v);
            expect(0, "aa_line[texel-256]", "a texel is not the measured one");
            break;
        }
    }

    /* long exact 45-degree lines through pixel centres, down-right and up-right: every pixel is on
     * the line, so its texel is (x - 1, y) */
    static const float diag[2][4] = { {0.5f, 0.5f, 271.5f, 271.5f}, {0.5f, 270.5f, 270.5f, 0.5f} };
    for (int k = 0; k < 2; k++) {
        aal_fill(aal_black, 272);
        aal_begin(1);
        aal_texture(AAL_COORD, 9u, 9u, 0u, 0x103u);
        aal_line(0xFFFFFFFFu, diag[k][0], diag[k][1], diag[k][2], diag[k][3]);
        aal_end("aa_line[texel-diagonal]");
        for (int x = 1; x < 270; x++) {
            const int y = k == 0 ? x : 270 - x;
            int u, v;
            if (y < 1) continue;
            aal_coord_at(x, y, &u, &v);
            if (u != x - 1 || v != y) {
                fprintf(stderr, "aa_line[texel-diagonal]: line %d pixel (%d,%d) read texel (%d,%d), want (%d,%d)\n", k,
                        x, y, u, v, x - 1, y);
                expect(0, "aa_line[texel-diagonal]", "a texel is not the measured rule's");
                break;
            }
        }
    }

    /* a slope of 1/2 through the centres of its even pixels, y shrinking and growing with x */
    for (int rise = 0; rise < 2; rise++) {
        aal_fill(aal_black, 272);
        aal_begin(1);
        aal_texture(AAL_COORD, 9u, 9u, 0u, 0x103u);
        aal_line(0xFFFFFFFFu, 100.5f, rise ? 50.5f : 58.5f, 116.5f, rise ? 58.5f : 50.5f);
        aal_end("aa_line[texel-on-rise]");
        for (int i = 0; i < 16; i += 2) {
            const int x = 100 + i, y = rise ? 50 + i / 2 : 58 - i / 2, want = rise ? y + 1 : y - 1;
            int u, v;
            aal_coord_at(x, y, &u, &v);
            if (u != x || v != want) {
                fprintf(stderr, "aa_line[texel-on-rise]: pixel (%d,%d) read texel (%d,%d), want (%d,%d)\n", x, y, u, v, x, want);
                expect(0, "aa_line[texel-on-rise]", "a centre on a flat line is not right of it");
                break;
            }
        }
    }

    /* flat shading (unmeasured; this file's choice): the coverage replaces the alpha flat shading
     * picks, the second vertex's */
    aal_fill(aal_black, 272);
    aal_begin(1);
    W(0x50, 0u);
    aal_alpha_readout();
    aal_line2(0xC0FFFFFFu, 0x20FFFFFFu, 38.375f, 6.1875f, 42.0625f, 17.8125f);
    W(0x50, 1u);
    aal_end("aa_line[alpha-flat-shading]");
    aal_check_steep_alpha_msg("aa_line[alpha-flat-shading]", -1, "a coverage alpha is not the rule's");

    /* (100, 50) to (103, 51) puts the centres of (100, 50) and (102, 50) a third of a pixel off the line, 85.33 in 1/256. The
     * line moves 85.32 a pixel: 85 above the first centre and, rounded down too, 86 below the third. */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_alpha_readout();
    aal_line(0xFFFFFFFFu, 100.0f, 50.0f, 103.0f, 51.0f);
    aal_end("aa_line[alpha-rounding]");
    static const int third[3] = { 43, 128, 42 };
    for (int i = 0; i < 3; i++)
        if ((int)(aal_px(100 + i, 50) & 0xFFu) != third[i]) {
            fprintf(stderr, "aa_line[alpha-rounding]: pixel (%d,50) alpha %u, the rule's %d\n", 100 + i,
                    aal_px(100 + i, 50) & 0xFFu, third[i]);
            expect(0, "aa_line[alpha-rounding]", "a coverage alpha is not the whole-number step's");
            break;
        }

    /* ge.c's own choice where the measurement is silent (ge_line_aa_grid in ge_shared.h), held so that a change to it is
     * made on purpose, not by accident. Not a PSP measurement. */
    /* a vertex off the 1/16 grid goes to the nearest 1/16: y = 12.34375 (197.5 / 16) is 12.375, so
     * row 12's centres lie 0.125 off the line, alpha 96 (the triangle snap or truncation: 80) */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_alpha_readout();
    aal_line(0xFFFFFFFFu, 100.0f, 12.34375f, 116.0f, 12.34375f);
    aal_end("aa_line[choice-grid]");
    for (int x = 100; x < 116; x++)
        if ((aal_px(x, 12) & 0xFFu) != 96u) {
            fprintf(stderr, "aa_line[choice-grid]: pixel (%d,12) alpha %u, the rule's 96\n", x, aal_px(x, 12) & 0xFFu);
            expect(0, "aa_line[choice-grid]", "a vertex off the 1/16 grid is not rounded to the nearest 1/16");
            break;
        }
    /* a line with no length on the grid leaves no pixel's diamond, so it draws nothing: measured in
     * the coverage readout (#3340, issuecomment-7291340849) */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_alpha_readout();
    aal_line(0xFFFFFFFFu, 100.0f, 60.1875f, 100.0f, 60.1875f);
    aal_end("aa_line[zero-length]");
    for (int y = 59; y < 62; y++)
        for (int x = 99; x < 102; x++)
            if ((aal_px(x, y) & 0x00FFFFFFu) != 0u) {
                fprintf(stderr, "aa_line[zero-length]: pixel (%d,%d) is %08x\n", x, y, aal_px(x, y));
                expect(0, "aa_line[zero-length]", "a line with no length drew a pixel");
                y = 62;
                break;
            }
    /* the row and the coverage come from the same line, the one on the grid (#5935): (100, 51.03125) to
     * (116, 50.02) is (100, 51.0625) to (116, 50) there, which lies in row 51 at column 100's centre,
     * 0.4707 above the pixel's own (alpha 8), though the exact line lies in row 50 */
    aal_fill(aal_black, 272);
    aal_begin(1);
    aal_alpha_readout();
    aal_line(0xFFFFFFFFu, 100.0f, 51.03125f, 116.0f, 50.02f);
    aal_end("aa_line[choice-row-grid]");
    if ((aal_px(100, 51) & 0xFFu) != 8u || (aal_px(100, 50) & 0x00FFFFFFu) != 0u) {
        fprintf(stderr, "aa_line[choice-row-grid]: pixel (100,51) is %08x and (100,50) %08x, the rule draws the "
                        "first with alpha 8\n", aal_px(100, 51), aal_px(100, 50));
        expect(0, "aa_line[choice-row-grid]", "a line's row and coverage do not come from the same line");
    }
    /* 0x25 reads its bit 0 alone, as the other enables do: 2 leaves antialiasing off */
    aal_fill(aal_black, 272);
    aal_begin(0);
    W(0x25, 2u);
    aal_alpha_readout();
    aal_steep(0xFFFFFFFFu);
    aal_end("aa_line[choice-enable-bit]");
    for (int i = 0; i < AAL_NSTEEP; i++)
        if ((aal_px(k_aal_steep[i].x, k_aal_steep[i].y) & 0xFFu) != 255u) {
            expect(0, "aa_line[choice-enable-bit]", "0x25 with bit 0 clear turned antialiasing on");
            break;
        }

    /* leave the memory this case used as it found it */
    memset(SR_HOST(AAL_FB), 0, 512u * 512u * 4u);
    memset(SR_HOST(AAL_COORD), 0, 512u * 512u * 4u);
    memset(SR_HOST(AAL_ROWS), 0, 512u * 64u * 4u);
    memset(SR_HOST(AAL_WHITE), 0, 256u * 4u);
    memset(SR_HOST(AAL_NARROW), 0, 256u * 64u * 4u);
}

static void print_mask(FILE *out, uint32_t mask) {
    if (!mask) { fputs("none", out); return; }
    const char *sep = "";
    for (unsigned i = 0; i < GE_PROFILE_CHECK_COUNT; i++)
        if (mask & GE_PROFILE_CHECK_MASK(i)) {
            fprintf(out, "%s%s", sep, ge_profile_check_name((GeProfileCheck)i));
            sep = ",";
        }
}

static GeCpuProfileStats snapshot(void) {
    GeCpuProfileStats s;
    memset(&s, 0, sizeof s);
    ge_cpu_profile_get(&s);
    return s;
}

static void configure(const char *cpu, const char *prim_profile, const char *stride,
                      const char *calibration) {
    env_set("SR_GPU_CPU_PROFILE", NULL);
    env_set("SR_GE_CPU_PROFILE", cpu);
    env_set("SR_GE_PRIM_PROFILE", prim_profile);
    env_set("SR_GE_PRIM_PROFILE_STRIDE", stride);
    env_set("SR_GE_PRIM_CALIBRATION", calibration);
    ge_cpu_profile_reset();
}

static void run_list(uint32_t list, const char *scenario) {
    expect(ge_run_list(list, 0) == 0, scenario, "list did not reach END");
}

static void run_scene(const char *scenario) {
    run_list(LIST_MAIN, scenario);
}

static void expect_consistent(const char *scenario, const GeCpuProfileStats *s) {
    char detail[256];
    uint32_t mask = ge_cpu_profile_validate(s, detail, sizeof detail);
    s_scenarios++;
    if (mask) {
        s_failures++;
        fprintf(stderr, "FAIL %s: production profile rejected (", scenario);
        print_mask(stderr, mask);
        fprintf(stderr, "): %s\n", detail);
    }
    expect(detail[0] == '\0', scenario, "a consistent block left a detail message");
    printf("SCENARIO %s mask=0x%" PRIx32 " commands=%" PRIu64 " primitive_commands=%" PRIu64
           " triangle_candidates=%" PRIu64 " drawn/clipped/rejected=%" PRIu64 "/%" PRIu64 "/%" PRIu64
           " decoded=%" PRIu64 " rejects=%" PRIu64 " list_ns=%" PRIu64 " gpu_hook_ns=%" PRIu64 "\n",
           scenario, mask, s->commands, s->primitive_commands,
           s->primitive_profile_triangle_candidates,
           s->primitive_profile_transform_triangles_drawn,
           s->primitive_profile_transform_triangles_clipped,
           s->primitive_profile_transform_triangles_rejected,
           s->primitive_profile_actual_decoded_vertices, s->primitive_profile_vertex_rejects,
           s->phase[GE_CPU_LIST_TOTAL].ns, s->phase[GE_CPU_GPU_HOOK].ns);
}

static int coarse_counters_zero(const GeCpuProfileStats *s) {
    static const GeCpuProfileStats zero;
    size_t from = offsetof(GeCpuProfileStats, phase);
    size_t to = offsetof(GeCpuProfileStats, primitive_profile_stride);
    return memcmp((const char *)s + from, (const char *)&zero + from, to - from) == 0;
}

static int sparse_counters_zero(const GeCpuProfileStats *s) {
    static const GeCpuProfileStats zero;
    size_t from = offsetof(GeCpuProfileStats, primitive_profile_draw_setup);
    return memcmp((const char *)s + from, (const char *)&zero + from, sizeof *s - from) == 0;
}

/* Every field, compared by the padding-free uint64_t runs so padding bytes never matter. */
static int same_profile(const GeCpuProfileStats *a, const GeCpuProfileStats *b) {
    size_t coarse = offsetof(GeCpuProfileStats, phase);
    size_t coarse_end = offsetof(GeCpuProfileStats, primitive_profile_stride);
    size_t sparse = offsetof(GeCpuProfileStats, primitive_profile_timer_pair_ns);
    return a->enabled == b->enabled &&
           a->primitive_profile_enabled == b->primitive_profile_enabled &&
           a->primitive_profile_calibration_enabled == b->primitive_profile_calibration_enabled &&
           a->primitive_profile_stride == b->primitive_profile_stride &&
           memcmp((const char *)a + coarse, (const char *)b + coarse, coarse_end - coarse) == 0 &&
           memcmp((const char *)a + sparse, (const char *)b + sparse, sizeof *a - sparse) == 0;
}

/* The populations each relation constrains must actually be produced by the scene, so a
 * relation cannot hold only because both of its sides are zero. */
static void expect_full_coverage(const char *scenario, const GeCpuProfileStats *s,
                                 int strip_cache, int vertex_cache, int hooked) {
    const GeCpuPhaseStats *p = s->phase;
    expect(s->enabled && s->primitive_profile_enabled && s->primitive_profile_calibration_enabled &&
           s->primitive_profile_stride == 1u, scenario, "profile configuration");
    expect(p[GE_CPU_LIST_TOTAL].ns > 0 && p[GE_CPU_COMMAND_DISPATCH].ns > 0 &&
           p[GE_CPU_PRIMITIVE].ns > 0 && p[GE_CPU_BLOCK_TRANSFER].ns > 0 &&
           p[GE_CPU_CLUT_LOAD].ns > 0, scenario, "coarse phases timed");
    expect(hooked ? (p[GE_CPU_GPU_HOOK].ns > 0 && s->flushes > 0)
                  : (p[GE_CPU_GPU_HOOK].calls == 0 && s->flushes == 0),
           scenario, "gpu hook and flush populations match the backend");
    expect(s->block_transfers > 0 && s->clut_loads > 0 && s->primitive_type[7] > 0 &&
           s->primitive_profile_patch_commands == 2u, scenario, "command kinds");
    expect(s->primitive_profile_through_triangle_candidates > 0 &&
           s->primitive_profile_transform_triangle_candidates > 0 &&
           s->primitive_profile_transform_triangles_drawn > 0 &&
           s->primitive_profile_transform_triangles_clipped > 0 &&
           s->primitive_profile_transform_triangles_rejected > 0,
           scenario, "triangle candidates and every acceptance verdict");
    expect(s->primitive_profile_non_triangle_primitives > 0 &&
           s->primitive_profile_vertex_rejects > 0 &&
           s->primitive_profile_actual_through_vertices > 0 &&
           s->primitive_profile_actual_transformed_vertices +
               s->primitive_profile_vertex_cache_hits <
               s->primitive_profile_transform_vertex_uses,
           scenario, "rejects and a skipped sprite-corner decode");
    /* The vertex cache serves the scene's repeated triangle vertices: the fan's shared first
     * vertex and the indexed strip's repeated index 0, plus, without the strip cache, every
     * strip vertex after the first triangle (see build_lists). Of the strip a type 7 goes on with,
     * those are the 3 repeats among the command's own 3 vertices: the 2 kept from the command before
     * are not read again. */
    expect(s->primitive_profile_vertex_cache_hits == (!vertex_cache ? 0u : strip_cache ? 5u : 18u),
           scenario, "vertex cache hits are the scene's repeated triangle vertices");
    /* Without the strip cache every reference decodes a vertex, except the 5 references to vertices that
     * an earlier command left for a type 7: 3 in the strip, 1 in the line strip, 1 in the sprite. */
    expect(strip_cache ? (s->primitive_profile_strip_cache_commands > 0 &&
                          s->strip_vertices_reused > 0 &&
                          s->primitive_profile_vertex_references > s->primitive_profile_vertices)
                       : (s->primitive_profile_strip_cache_commands == 0 &&
                          s->strip_vertices_reused == 0 &&
                          s->primitive_profile_vertex_references == s->primitive_profile_vertices + 5u),
           scenario, "strip-cache population matches the cache switch");
    for (unsigned i = 0; i < GE_PRIM_PROFILE_PHASE_COUNT; i++)
        expect(s->primitive_profile_phase[i].calls > 0 && s->primitive_profile_eligible[i] > 0,
               scenario, "every sparse phase sampled at stride 1");
    expect(s->primitive_profile_sampled_total.calls > 0 &&
           s->primitive_profile_empty_control.calls > 0, scenario, "calibration samples");
}

/* ---- Fault injection ---- */

typedef void (*Mutation)(GeCpuProfileStats *s);

static uint64_t nested_ns(const GeCpuProfileStats *s) {
    return s->phase[GE_CPU_COMMAND_DISPATCH].ns + s->phase[GE_CPU_PRIMITIVE].ns +
           s->phase[GE_CPU_BLOCK_TRANSFER].ns + s->phase[GE_CPU_CLUT_LOAD].ns +
           s->phase[GE_CPU_FLUSH].ns;
}

static void m_hook_outside_primitive(GeCpuProfileStats *s) {
    s->phase[GE_CPU_GPU_HOOK].ns = s->phase[GE_CPU_PRIMITIVE].ns + 1u;
}
static void m_dispatch_overrun(GeCpuProfileStats *s) {
    s->phase[GE_CPU_COMMAND_DISPATCH].ns += s->phase[GE_CPU_LIST_TOTAL].ns - nested_ns(s) + 1u;
}
static void m_nested_sum_wraps(GeCpuProfileStats *s) {
    /* A wrapping sum would come to exactly 0 <= list_total. */
    s->phase[GE_CPU_FLUSH].ns = UINT64_MAX - (nested_ns(s) - s->phase[GE_CPU_FLUSH].ns) + 1u;
}
static void m_primitive_phase_unpaired(GeCpuProfileStats *s) {
    s->phase[GE_CPU_PRIMITIVE].calls++;
}
static void m_list_calls_unpaired(GeCpuProfileStats *s) {
    s->phase[GE_CPU_LIST_TOTAL].calls++;
}
static void m_block_phase_unpaired(GeCpuProfileStats *s) {
    s->phase[GE_CPU_BLOCK_TRANSFER].calls++;
}
static void m_flush_phase_unpaired(GeCpuProfileStats *s) {
    s->phase[GE_CPU_FLUSH].calls++;
}
static void m_clut_load_unended(GeCpuProfileStats *s) {
    s->clut_loads = s->phase[GE_CPU_CLUT_LOAD].calls + 1u;
}
static void m_command_undercount(GeCpuProfileStats *s) {
    s->commands = s->primitive_commands + s->block_transfers + s->clut_loads + s->flushes - 1u;
}
static void m_command_bound_wraps(GeCpuProfileStats *s) {
    /* Block transfers stay paired with their phase calls; a wrapping sum of the command
     * kinds would fall back below commands. */
    s->block_transfers = UINT64_MAX;
    s->phase[GE_CPU_BLOCK_TRANSFER].calls = UINT64_MAX;
}
static void m_command_bound_wraps_last(GeCpuProfileStats *s) {
    /* The same with the overflow on the last term of the sum. */
    s->flushes = UINT64_MAX;
    s->phase[GE_CPU_FLUSH].calls = UINT64_MAX;
}
static void m_patch_without_command(GeCpuProfileStats *s) {
    s->primitive_profile_patch_commands++;
}
static void m_command_without_draw(GeCpuProfileStats *s) {
    /* One primitive command (with its phase call) that is neither a draw nor a patch: the
     * exact relation fails from below. */
    s->primitive_commands++;
    s->phase[GE_CPU_PRIMITIVE].calls++;
}
static void m_type_sum_wraps(GeCpuProfileStats *s) {
    /* Both profiles agree per type; a wrapping type sum would come back to
     * primitive_commands. */
    uint64_t type7 = s->primitive_type[7];
    s->primitive_type[7] = s->primitive_profile_commands[7] = UINT64_MAX;
    s->primitive_type[0] += type7 + 1u;
    s->primitive_profile_commands[0] += type7 + 1u;
}
static void m_type_slot_overcount(GeCpuProfileStats *s) {
    uint64_t types = 0;
    for (unsigned i = 0; i < 8; i++) types += s->primitive_type[i];
    s->primitive_type[3] += s->primitive_commands - types + 1u;
}
static void m_decode_use_drift(GeCpuProfileStats *s) {
    s->vertex_decode_uses++;
}
static void m_strip_reuse_drift(GeCpuProfileStats *s) {
    s->strip_vertices_reused++;
}
static void m_submitted_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_submitted[3]++;
}
static void m_submitted_sum_wraps(GeCpuProfileStats *s) {
    /* type 7 submits nothing; a wrapping sum would come back to the true total. */
    s->primitive_profile_submitted[7] = UINT64_MAX;
    s->primitive_profile_submitted[0]++;
}
static void m_submitted_sum_exceeds(GeCpuProfileStats *s) {
    /* The parts before the last already equal the expected total; the last pushes the sum
     * past UINT64_MAX, which must not compare equal. */
    s->primitive_profile_submitted[7] = UINT64_MAX;
}
static void m_through_candidate_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_through_triangle_candidates++;
}
static void m_mode_split_wraps(GeCpuProfileStats *s) {
    /* Transform candidates at UINT64_MAX with verdicts to match; a wrapping through +
     * transform sum would come back to triangle_candidates. */
    uint64_t transform = s->primitive_profile_transform_triangle_candidates;
    s->primitive_profile_transform_triangle_candidates = UINT64_MAX;
    s->primitive_profile_through_triangle_candidates += transform + 1u;
    s->primitive_profile_transform_triangles_drawn =
        UINT64_MAX - s->primitive_profile_transform_triangles_clipped -
        s->primitive_profile_transform_triangles_rejected;
}
static void m_triangle_reference_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_triangle_vertex_references++;
}
static void m_reference_split_wraps(GeCpuProfileStats *s) {
    uint64_t triangle = s->primitive_profile_triangle_vertex_references;
    s->primitive_profile_triangle_vertex_references = UINT64_MAX;
    s->primitive_profile_non_triangle_vertex_references += triangle + 1u;
}
static void m_triangle_use_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_triangle_vertex_uses++;
}
static void m_transform_vertices_drift(GeCpuProfileStats *s) {
    s->primitive_profile_transform_vertices++;
}
static void m_transform_use_overcount(GeCpuProfileStats *s) {
    /* Through + transform uses no longer sum to the uses; transform_vertices follows. */
    s->primitive_profile_transform_vertex_uses++;
    s->primitive_profile_transform_vertices++;
}
static void m_use_split_wraps(GeCpuProfileStats *s) {
    uint64_t triangle = s->primitive_profile_triangle_vertex_uses;
    s->primitive_profile_triangle_vertex_uses = UINT64_MAX;
    s->primitive_profile_non_triangle_vertex_uses += triangle + 1u;
}
static void m_references_undercount(GeCpuProfileStats *s) {
    /* Lower the total and its triangle split together, just below the uses. */
    uint64_t d = s->primitive_profile_vertex_references - s->primitive_profile_vertices + 1u;
    s->primitive_profile_triangle_vertex_references -= d;
    s->primitive_profile_vertex_references -= d;
}
static void m_reject_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_vertex_rejects = s->primitive_profile_non_triangle_vertex_references + 1u;
}
static void m_decoded_total_drift(GeCpuProfileStats *s) {
    s->primitive_profile_actual_decoded_vertices++;
}
static void m_through_decode_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_actual_through_vertices++;
    s->primitive_profile_actual_decoded_vertices++;
}
static void m_transform_decode_overcount(GeCpuProfileStats *s) {
    uint64_t extra = s->primitive_profile_transform_vertex_uses + 1u -
                     s->primitive_profile_actual_transformed_vertices;
    s->primitive_profile_actual_transformed_vertices += extra;
    s->primitive_profile_actual_decoded_vertices += extra;
}
static void m_skipped_decode_without_reject(GeCpuProfileStats *s) {
    /* One reject fewer than the transform decodes neither a reject nor a vertex cache hit
     * explains; the through decodes still match. */
    s->primitive_profile_vertex_rejects = s->primitive_profile_transform_vertex_uses -
                                          s->primitive_profile_actual_transformed_vertices -
                                          s->primitive_profile_vertex_cache_hits - 1u;
}
static void m_vertex_cache_hit_overcount(GeCpuProfileStats *s) {
    /* More cache hits than the transform uses that were not decoded. */
    s->primitive_profile_vertex_cache_hits = s->primitive_profile_transform_vertex_uses -
                                             s->primitive_profile_actual_transformed_vertices + 1u;
}
static void m_vertex_cache_eligible_kept(GeCpuProfileStats *s) {
    /* A use left in the fetch/decode eligible population though no use explains it. */
    s->primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE]++;
}
static void m_calibration_bound_exceeds(GeCpuProfileStats *s) {
    /* Decodes just large enough that decoded + candidates exceeds UINT64_MAX, with more
     * control samples than decodes: a bound past UINT64_MAX holds for any count, so only
     * the through decodes (moved to keep the mode split) disagree with their uses. */
    uint64_t decoded = UINT64_MAX - s->primitive_profile_triangle_candidates + 1u;
    s->primitive_profile_actual_decoded_vertices = decoded;
    s->primitive_profile_actual_through_vertices =
        decoded - s->primitive_profile_actual_transformed_vertices;
    s->primitive_profile_empty_control.calls = decoded + 1u;
}
static void m_decode_split_wraps(GeCpuProfileStats *s) {
    /* A wrapping through + transformed sum would come back to decoded; both modes now also
     * disagree with their uses. */
    uint64_t through = s->primitive_profile_actual_through_vertices;
    s->primitive_profile_actual_through_vertices = UINT64_MAX;
    s->primitive_profile_actual_transformed_vertices += through + 1u;
}
static void m_decision_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_transform_triangles_drawn++;
}
static void m_decision_sum_wraps(GeCpuProfileStats *s) {
    uint64_t rejected = s->primitive_profile_transform_triangles_rejected;
    s->primitive_profile_transform_triangles_rejected = UINT64_MAX;
    s->primitive_profile_transform_triangles_clipped += rejected + 1u;
}
static void m_fetch_sample_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_phase[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE].calls =
        s->primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE] + 1u;
}
static void m_lighting_sample_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_phase[GE_PRIM_PROFILE_LIGHTING].calls =
        s->primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING] + 1u;
}
static void m_draw_setup_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_draw_setup.calls = s->primitive_profile_draw_setup_eligible + 1u;
}
static void m_sampled_total_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_sampled_total.calls = s->primitive_profile_triangle_candidates + 1u;
}
static void m_control_overcount(GeCpuProfileStats *s) {
    s->primitive_profile_empty_control.calls = s->primitive_profile_actual_decoded_vertices +
                                               s->primitive_profile_triangle_candidates + 1u;
}
static void m_two_faults(GeCpuProfileStats *s) {
    m_hook_outside_primitive(s);
    m_decision_overcount(s);
}

#define BIT(check) GE_PROFILE_CHECK_MASK(GE_PROFILE_CHECK_##check)

typedef struct Fault {
    const char *name;
    Mutation mutate;
    uint32_t want;
} Fault;

/* Faults for a block with both profiles and calibration enabled. */
static const Fault s_full_faults[] = {
    { "hook_outside_primitive", m_hook_outside_primitive, BIT(PHASE_NESTING) },
    { "dispatch_overrun", m_dispatch_overrun, BIT(PHASE_NESTING) },
    { "nested_sum_wraps", m_nested_sum_wraps, BIT(PHASE_NESTING) },
    { "primitive_phase_unpaired", m_primitive_phase_unpaired, BIT(PHASE_CALLS) },
    { "list_calls_unpaired", m_list_calls_unpaired, BIT(PHASE_CALLS) },
    { "block_phase_unpaired", m_block_phase_unpaired, BIT(PHASE_CALLS) },
    { "flush_phase_unpaired", m_flush_phase_unpaired, BIT(PHASE_CALLS) },
    { "clut_load_unended", m_clut_load_unended, BIT(PHASE_CALLS) },
    { "command_undercount", m_command_undercount, BIT(COMMAND_BOUND) },
    { "command_bound_wraps", m_command_bound_wraps, BIT(COMMAND_BOUND) },
    { "command_bound_wraps_last", m_command_bound_wraps_last, BIT(COMMAND_BOUND) },
    { "patch_without_command", m_patch_without_command, BIT(PRIMITIVE_TYPES) },
    { "command_without_draw", m_command_without_draw, BIT(PRIMITIVE_TYPES) },
    { "type_sum_wraps", m_type_sum_wraps, BIT(PRIMITIVE_TYPES) },
    { "type_slot_overcount", m_type_slot_overcount, BIT(PRIMITIVE_TYPES) | BIT(PROFILE_AGREEMENT) },
    { "decode_use_drift", m_decode_use_drift, BIT(PROFILE_AGREEMENT) },
    { "strip_reuse_drift", m_strip_reuse_drift, BIT(PROFILE_AGREEMENT) },
    { "submitted_overcount", m_submitted_overcount, BIT(SUBMITTED_SPLIT) },
    { "submitted_sum_wraps", m_submitted_sum_wraps, BIT(SUBMITTED_SPLIT) },
    { "submitted_sum_exceeds", m_submitted_sum_exceeds, BIT(SUBMITTED_SPLIT) },
    { "through_candidate_overcount", m_through_candidate_overcount, BIT(TRIANGLE_MODE_SPLIT) },
    { "mode_split_wraps", m_mode_split_wraps, BIT(TRIANGLE_MODE_SPLIT) },
    { "triangle_reference_overcount", m_triangle_reference_overcount, BIT(REFERENCE_SPLIT) },
    { "reference_split_wraps", m_reference_split_wraps, BIT(REFERENCE_SPLIT) },
    { "triangle_use_overcount", m_triangle_use_overcount, BIT(USE_SPLIT) },
    { "transform_use_overcount", m_transform_use_overcount, BIT(USE_SPLIT) },
    { "transform_vertices_drift", m_transform_vertices_drift, BIT(USE_SPLIT) },
    { "use_split_wraps", m_use_split_wraps, BIT(USE_SPLIT) },
    { "references_undercount", m_references_undercount, BIT(REFERENCES_COVER_USES) },
    { "reject_overcount", m_reject_overcount, BIT(REJECT_BOUND) },
    { "decoded_total_drift", m_decoded_total_drift, BIT(DECODE_SPLIT) },
    { "decode_split_wraps", m_decode_split_wraps, BIT(DECODE_SPLIT) | BIT(DECODE_COVERAGE) },
    { "through_decode_overcount", m_through_decode_overcount, BIT(DECODE_COVERAGE) },
    { "transform_decode_overcount", m_transform_decode_overcount, BIT(DECODE_COVERAGE) },
    { "skipped_decode_without_reject", m_skipped_decode_without_reject, BIT(DECODE_COVERAGE) },
    { "vertex_cache_hit_overcount", m_vertex_cache_hit_overcount, BIT(DECODE_COVERAGE) },
    { "vertex_cache_eligible_kept", m_vertex_cache_eligible_kept, BIT(DECODE_COVERAGE) },
    { "calibration_bound_exceeds", m_calibration_bound_exceeds, BIT(DECODE_COVERAGE) },
    { "decision_overcount", m_decision_overcount, BIT(TRIANGLE_DECISIONS) },
    { "decision_sum_wraps", m_decision_sum_wraps, BIT(TRIANGLE_DECISIONS) },
    { "fetch_sample_overcount", m_fetch_sample_overcount, BIT(SAMPLE_BOUND) },
    { "lighting_sample_overcount", m_lighting_sample_overcount, BIT(SAMPLE_BOUND) },
    { "draw_setup_overcount", m_draw_setup_overcount, BIT(SAMPLE_BOUND) },
    { "sampled_total_overcount", m_sampled_total_overcount, BIT(CALIBRATION_BOUND) },
    { "control_overcount", m_control_overcount, BIT(CALIBRATION_BOUND) },
    { "two_faults", m_two_faults, BIT(PHASE_NESTING) | BIT(TRIANGLE_DECISIONS) },
};

static void expect_fault(const char *base, const GeCpuProfileStats *production,
                         const Fault *fault) {
    GeCpuProfileStats s;
    char detail[256];
    char label[128];
    memcpy(&s, production, sizeof s);
    fault->mutate(&s);
    uint32_t mask = ge_cpu_profile_validate(&s, detail, sizeof detail);
    snprintf(label, sizeof label, "%s/%s", base, fault->name);
    s_faults++;
    if (mask != fault->want) {
        s_failures++;
        fprintf(stderr, "FAIL %s: want ", label);
        print_mask(stderr, fault->want);
        fprintf(stderr, ", got ");
        print_mask(stderr, mask);
        fprintf(stderr, " (%s)\n", detail);
        return;
    }
    /* The detail names the lowest-numbered failed check. */
    unsigned lowest = 0;
    while (!(mask & GE_PROFILE_CHECK_MASK(lowest))) lowest++;
    const char *name = ge_profile_check_name((GeProfileCheck)lowest);
    expect(strncmp(detail, name, strlen(name)) == 0 && detail[strlen(name)] == ':',
           label, "detail does not name the lowest failed check");
}

static void expect_faults(const char *base, const GeCpuProfileStats *production) {
    for (size_t i = 0; i < sizeof s_full_faults / sizeof s_full_faults[0]; i++)
        expect_fault(base, production, &s_full_faults[i]);
}

static void expect_api_contract(void) {
    char detail[64];
    uint32_t all = GE_PROFILE_CHECK_MASK(GE_PROFILE_CHECK_COUNT) - 1u;
    expect(ge_cpu_profile_validate(NULL, detail, sizeof detail) == all &&
           strcmp(detail, "no profile snapshot") == 0, "api", "NULL snapshot fails closed");
    GeCpuProfileStats zero;
    memset(&zero, 0, sizeof zero);
    expect(ge_cpu_profile_validate(&zero, NULL, 0) == 0, "api", "all-zero block without detail");
    zero.enabled = zero.primitive_profile_enabled = zero.primitive_profile_calibration_enabled = 1;
    expect(ge_cpu_profile_validate(&zero, detail, sizeof detail) == 0, "api",
           "enabled block with zero samples");
    expect(strcmp(ge_profile_check_name(GE_PROFILE_CHECK_COUNT), "unknown") == 0, "api",
           "out-of-range check name");
    for (unsigned i = 0; i < GE_PROFILE_CHECK_COUNT; i++)
        for (unsigned j = i + 1; j < GE_PROFILE_CHECK_COUNT; j++)
            expect(strcmp(ge_profile_check_name((GeProfileCheck)i),
                          ge_profile_check_name((GeProfileCheck)j)) != 0, "api", "duplicate name");
}

static uint32_t vram_expected_cpu_address(uint32_t address) {
    uint32_t phys = SR_PHYS(address);
    uint32_t region = (phys >> 21) & 3u;
    uint32_t offset = phys & 0x001FFFFFu;
    if (region == 1u) {
        offset ^= 0x2040u;
    } else if (region == 3u) {
        uint32_t bank = (offset >> 5) & 0x1Fu;
        bank = ((bank << 1) | (bank >> 4)) & 0x1Fu;
        offset = (offset & ~0x3E0u) | (bank << 5);
        offset ^= 0x2040u;
    }
    return 0x04000000u + offset;
}

static void test_vram_mirror_cpu_stores(void) {
    static const uint32_t mirrors[] = {
        0x04000000u, 0x04200000u, 0x04400000u, 0x04600000u,
        0x44000000u, 0x44200000u, 0x44400000u, 0x44600000u,
    };
    const uint32_t offset = 0x00010100u;
    const uint32_t value = 0x78563412u;
    for (size_t mirror = 0; mirror < sizeof mirrors / sizeof mirrors[0]; mirror++) {
        uint32_t address = mirrors[mirror] + offset;
        MEM_W32(address, value);
        for (unsigned byte = 0; byte < 4u; byte++) {
            uint32_t source = address + byte;
            uint32_t physical = vram_expected_cpu_address(source);
            uint8_t actual = MEM_R8(physical);
            uint8_t expected = (uint8_t)(value >> (byte * 8u));
            char detail[128];
            snprintf(detail, sizeof detail,
                     "mirror %08" PRIx32 " byte %u maps to %08" PRIx32,
                     mirrors[mirror], byte, physical);
            expect(actual == expected, "vram_mirror_store", detail);
        }
        MEM_W32(0x04000000u + offset, value);
        expect(MEM_R32(address) == value, "vram_mirror_read",
               "CPU load through each cached and uncached mirror returns the physical bytes");
    }
    static const uint32_t boundaries[] = { 0x1Fu, 0x3Fu, 0x1FFFu };
    static const size_t swizzled_mirrors[] = { 1u, 3u, 5u, 7u };
    for (size_t m = 0; m < sizeof swizzled_mirrors / sizeof swizzled_mirrors[0]; m++) {
        for (size_t b = 0; b < sizeof boundaries / sizeof boundaries[0]; b++) {
            uint32_t address = mirrors[swizzled_mirrors[m]] + boundaries[b];
            MEM_W32(address, value);
            for (unsigned byte = 0; byte < 4u; byte++) {
                uint32_t physical = vram_expected_cpu_address(address + byte);
                expect(MEM_R8(physical) == (uint8_t)(value >> (byte * 8u)),
                       "vram_mirror_boundary",
                       "scalar word stores translate every byte across 32-byte, 64-byte, and 8 KiB boundaries");
            }
        }
    }
    expect(!sr_guest_span_readable(0x0420003Fu, 2u) &&
           !sr_guest_span_writable(0x0460001Fu, 2u),
           "vram_mirror_bulk", "swizzled mirrors reject non-contiguous bulk spans");
    expect(sr_guest_span_readable(0x04200100u, 4u) &&
           sr_guest_span_readable(0x04400100u, 4u),
           "vram_mirror_bulk", "contiguous swizzled blocks and the linear mirror stay accessible");
}

/* ---- BOUNDINGBOX / BJUMP conditional rendering (issue #1372) ----
 *
 * The sceGuBeginObject/sceGuEndObject shape inside a CALLed sublist: OFFSETADDR (VADDR and the
 * BJUMP target are offset-relative, like JUMP's), BASE and VADDR, BOUNDINGBOX, BASE and a BJUMP
 * past the object, then the object itself (a red sprite at (10,10) and a FRAMEBUFPTR switch)
 * and RET.  After the RET the main list JUMPs to a tail that draws a green sprite at (30,10);
 * the JUMP target and the sprite's VADDR need the caller's offset, so the list reaches END and
 * draws green only if the PC, the call stack and the offset came back intact.  A skipped object leaves no red pixel and no framebuffer switch, so green
 * lands in framebuffer A; an object that runs draws red and moves green to framebuffer B.
 * Each case runs on the software rasterizer and again through the GPU hook seam the Vulkan
 * backend fills, and both must execute the same PRIM commands. */

extern unsigned long g_ge_prim_count;

#define LIST_BBOX       0x08118000u
#define LIST_BBOX_SUB   0x0811A000u
#define LIST_BBOX_TAIL  0x0811C000u
#define BBOX_VERTS      0x08320000u
#define BBOX_INDICES    0x08328000u
#define BBOX_SPRITES    0x08329000u
#define BBOX_FB_A       0x041A0000u
#define BBOX_FB_B       0x041C0000u
#define BBOX_SUB_OFFSET 0x00010000u          /* OFFSETADDR 0x000100 in the sublist */
#define BBOX_SENTINEL   0xFF5A5A5Au
#define BBOX_RED        0xFF0000FFu
#define BBOX_GREEN      0xFF00FF00u
#define BBOX_THROUGH16  ((7u << 2) | (2u << 7) | (1u << 23))

typedef struct {
    const char *name;
    uint32_t vtype;     /* VERTEXTYPE in force at BOUNDINGBOX */
    uint32_t vaddr;     /* box vertices */
    int count;          /* BOUNDINGBOX count; -1 emits no BOUNDINGBOX at all */
    int small_scissor;  /* scissor (0,0)-(99,271): the box is beyond its right edge only */
    int stall;          /* stall the list on the BJUMP word, then resume it */
    int skip;           /* expected: BJUMP takes its branch */
} BboxCase;

/* BASE supplies address bits 24-27 and OFFSETADDR is added, as sceGuBeginObject relies on. */
static uint32_t bbox_sub_base(uint32_t addr) {
    return (addr >> 8) & 0x0F0000u;
}
static uint32_t bbox_sub_rel(uint32_t addr) {
    return (addr - BBOX_SUB_OFFSET) & 0x00FFFFFFu;
}

static uint32_t bbox_px(uint32_t fb, unsigned x, unsigned y) {
    return fb + (y * 512u + x) * 4u;
}

/* Returns the address of the BJUMP word. */
static uint32_t build_bbox_list(const BboxCase *c, uint32_t sprite_a, uint32_t sprite_b) {
    s_pc = LIST_BBOX_SUB;
    W(0x13, BBOX_SUB_OFFSET >> 8);                     /* OFFSETADDR */
    W(0x10, bbox_sub_base(c->vaddr));                  /* BASE */
    W(0x01, bbox_sub_rel(c->vaddr));                   /* VADDR */
    if (c->count >= 0) W(0x07, (uint32_t)c->count);    /* BOUNDINGBOX */
    W(0x10, bbox_sub_base(LIST_BBOX_SUB));             /* BASE for the BJUMP target */
    uint32_t bjump = s_pc;
    W(0x09, 0);                                        /* BJUMP, patched below */
    W(0x12, BBOX_THROUGH16);                           /* the object: state and a draw */
    W(0x01, bbox_sub_rel(sprite_a));
    W(0x04, (6u << 16) | 2u);                          /* PRIM: sprite A */
    W(0x9C, BBOX_FB_B & 0xFFFFFFu);                    /* FRAMEBUFPTR -> B */
    uint32_t after_object = s_pc;
    W(0x0B, 0);                                        /* RET */
    uint32_t end_pc = s_pc;
    s_pc = bjump;                                      /* as sceGuEndObject patches it */
    W(0x09, bbox_sub_rel(after_object));
    s_pc = end_pc;

    s_pc = LIST_BBOX_TAIL;
    W(0x12, BBOX_THROUGH16);
    prim(6u, 2u, sprite_b);                            /* sprite B */
    W(0x0F, 0);                                        /* FINISH */
    W(0x0C, 0);                                        /* END */

    s_pc = LIST_BBOX;
    emit_setup();
    W(0x9C, BBOX_FB_A & 0xFFFFFFu); W(0x9D, 512u); W(0xD2, 3u);
    W(0x1D, 0); W(0x1F, 0); W(0x20, 0); W(0x21, 0); W(0x22, 0);   /* cull, fog, dither, */
    W(0x24, 0); W(0x27, 0); W(0x28, 0); W(0xD3, 0);               /* blend, tests, logic op, */
    W(0xE8, 0); W(0xE9, 0);                                       /* clear mode and masks off */
    if (c->small_scissor) W(0xD5, (271u << 10) | 99u);
    W(0x12, c->vtype);
    W(0x02, BBOX_INDICES & 0xFFFFFFu);                 /* IADDR */
    W(0x0A, LIST_BBOX_SUB & 0xFFFFFFu);                /* CALL */
    W(0x08, LIST_BBOX_TAIL & 0xFFFFFFu);               /* JUMP */
    return bjump;
}

/* The developer VRAM viewer's decoder (#314): each colour PSM expands as the texture decoder
 * expands it, DEPTH16 is the VRAMDUMP grey, rows follow the stride, unsupported or unreadable
 * requests read nothing, and guest memory is left as it was. */
static void test_ge_vram_view_decode(void) {
    static const uint32_t base = 0x041C0000u;
    static const uint16_t p16[2][4] = {
        {0x001Fu, 0x07E0u, 0xDEADu, 0xBEEFu},
        {0xF800u, 0x0000u, 0xDEADu, 0xBEEFu},
    };
    uint8_t before[64];
    uint32_t out[8];
    for (unsigned y = 0; y < 2u; y++)
        for (unsigned x = 0; x < 4u; x++)
            memcpy(SR_HOST(base + (y * 4u + x) * 2u), &p16[y][x], 2u);
    memcpy(before, SR_HOST(base), sizeof before);

    /* 5650, a 2x2 window of a stride-4 surface: the second row starts one stride on. */
    memset(out, 0xA5, sizeof out);
    expect(ge_vram_decode_surface(base, 2u, 2u, 4u, 0u, out) == 1, "vram_view", "5650 decodes");
    expect(out[0] == 0xFF0000FFu && out[1] == 0xFF00FF00u && out[2] == 0xFFFF0000u &&
           out[3] == 0xFF000000u, "vram_view", "5650 expands each channel and is opaque");
    expect(out[4] == 0xA5A5A5A5u, "vram_view", "nothing is written past width * height");

    uint16_t v5551[2] = {0x801Fu, 0x7C00u};
    memcpy(SR_HOST(base + 0x100u), v5551, sizeof v5551);
    expect(ge_vram_decode_surface(base + 0x100u, 2u, 1u, 2u, 1u, out) == 1 &&
           out[0] == 0xFF0000FFu && out[1] == 0x00FF0000u, "vram_view",
           "5551 takes alpha from bit 15");
    uint16_t v4444 = 0x1234u;
    memcpy(SR_HOST(base + 0x110u), &v4444, 2u);
    expect(ge_vram_decode_surface(base + 0x110u, 1u, 1u, 1u, 2u, out) == 1 &&
           out[0] == 0x11223344u, "vram_view", "4444 scales each nibble by 17");
    uint32_t v8888 = 0x80402010u;
    memcpy(SR_HOST(base + 0x120u), &v8888, 4u);
    expect(ge_vram_decode_surface(base + 0x120u, 1u, 1u, 1u, 3u, out) == 1 &&
           out[0] == 0x80402010u, "vram_view", "8888 is the stored word");
    const uint32_t saved_fmt = ge_state_ptr()->fbfmt;
    ge_state_ptr()->fbfmt = 0u;
    uint16_t depth = 0xABCDu;
    memcpy(SR_HOST((base + 0x130u) ^ 0x2040u), &depth, 2u);
    expect(ge_vram_decode_surface(base + 0x130u, 1u, 1u, 1u, 11u, out) == 1 &&
           out[0] == 0xFFABABABu, "vram_view",
           "DEPTH16 is its high byte as opaque grey, read where the GE stored it");
    ge_state_ptr()->fbfmt = saved_fmt;

    memset(out, 0xA5, sizeof out);
    expect(!ge_vram_decode_surface(base, 0u, 1u, 4u, 0u, out) &&
           !ge_vram_decode_surface(base, 4u, 1u, 2u, 0u, out) &&
           !ge_vram_decode_surface(base, 1u, 1u, 1u, 4u, out) &&
           !ge_vram_decode_surface(base, GE_VRAM_VIEW_MAX_WIDTH + 1u, 1u,
                                   GE_VRAM_VIEW_MAX_WIDTH + 1u, 0u, out) &&
           !ge_vram_decode_surface(base, 1u, 1u, 1u, 0u, NULL) &&
           !ge_vram_decode_surface(0xFFFFF000u, 4u, 4u, 4u, 3u, out),
           "vram_view", "a zero size, short stride, unknown format, oversize, NULL output or "
           "unreadable rectangle is refused");
    expect(out[0] == 0xA5A5A5A5u, "vram_view", "a refused request writes nothing");
    expect(memcmp(before, SR_HOST(base), sizeof before) == 0, "vram_view",
           "decoding leaves guest memory as it was");

    /* The bound texture goes through the texture decoder with the GE state as it is; the
     * state is only read. */
    GeState *state = ge_state_ptr();
    GeState saved = *state;
    uint32_t texels[2] = {0x11223344u, 0x55667788u};
    memcpy(SR_HOST(base + 0x200u), texels, sizeof texels);
    state->tex_addr = base + 0x200u;
    state->tex_w = 2;
    state->tex_h = 1;
    state->tex_bufw = 2u;
    state->tex_fmt = 3u;
    state->tex_swizzle = 0;
    GeState staged = *state;
    memset(out, 0, sizeof out);
    expect(ge_vram_decode_bound_texture(out, 8u) == 1 && out[0] == 0x11223344u &&
           out[1] == 0x55667788u, "vram_view", "the bound texture decodes as the sampler reads it");
    expect(memcmp(&staged, state, sizeof staged) == 0, "vram_view",
           "decoding the bound texture leaves the GE state as it was");
    expect(ge_vram_decode_bound_texture(out, 1u) == 0, "vram_view",
           "a texture larger than the buffer is refused");
    g_ge_capture_active = 1;
    expect(ge_vram_decode_bound_texture(out, 8u) == 0, "vram_view",
           "no texture is decoded while a GE capture runs");
    g_ge_capture_active = 0;
    state->tex_addr = 0xFFFFF000u;
    expect(ge_vram_decode_bound_texture(out, 8u) == 0, "vram_view",
           "an unreadable texture is refused");
    *state = saved;
    printf("VRAM_VIEW decode cases=11\n");
}

/* The viewer's sources and decode (#314), the functions gui.c's pause page calls: which
 * buffer, stride, size and format each source names (the depth buffer's GE-local ZBP folded
 * onto VRAM, its stride falling back to FBW and then 512), sources the state does not name are
 * absent, and a decode is opaque, sized as asked, and refused without writing. */
static void test_ge_vram_view_sources(void) {
    static const uint32_t base = 0x041C0000u;
    GeState *state = ge_state_ptr();
    GeState saved = *state;
    GeVramSources src;
    uint32_t out[8], w = 99u, h = 99u;

    memset(state, 0, sizeof(*state));
    ge_vram_view_sources(0x44088000u, 512u, 7u, 0, &src);
    expect(!src.present[GE_VRAM_VIEW_DISPLAY] && !src.present[GE_VRAM_VIEW_DRAW] &&
           !src.present[GE_VRAM_VIEW_DEPTH] && !src.present[GE_VRAM_VIEW_TEXTURE],
           "vram_view_sources", "nothing named, nothing offered");

    ge_vram_view_sources(0x44088000u, 512u, 7u, 1, &src);
    expect(src.present[GE_VRAM_VIEW_DISPLAY] && src.window[GE_VRAM_VIEW_DISPLAY].addr == 0x44088000u &&
           src.window[GE_VRAM_VIEW_DISPLAY].stride == 512u &&
           src.window[GE_VRAM_VIEW_DISPLAY].width == 480u &&
           src.window[GE_VRAM_VIEW_DISPLAY].height == 272u &&
           src.window[GE_VRAM_VIEW_DISPLAY].format == 3u, "vram_view_sources",
           "the display is the shown buffer at its stride, 480 x 272, in its colour format");

    state->fbp = 0x00044000u;
    state->fbw = 512u;
    state->fbfmt = 1u;
    state->zbp = 0x00110000u;
    ge_vram_view_sources(0, 0, 0, 0, &src);
    expect(src.present[GE_VRAM_VIEW_DRAW] && src.window[GE_VRAM_VIEW_DRAW].addr == 0x04044000u &&
           src.window[GE_VRAM_VIEW_DRAW].stride == 512u && src.window[GE_VRAM_VIEW_DRAW].format == 1u &&
           src.window[GE_VRAM_VIEW_DRAW].width == 480u && src.window[GE_VRAM_VIEW_DRAW].height == 272u &&
           src.window[GE_VRAM_VIEW_DEPTH].width == 480u && src.window[GE_VRAM_VIEW_DEPTH].height == 272u,
           "vram_view_sources", "the draw target is the GE-local FBP folded onto VRAM, 480 x 272 at FBW "
           "in FBPSM, and the depth buffer is 480 x 272");
    expect(src.present[GE_VRAM_VIEW_DEPTH] && src.window[GE_VRAM_VIEW_DEPTH].addr == 0x04110000u &&
           src.window[GE_VRAM_VIEW_DEPTH].stride == 512u &&
           src.window[GE_VRAM_VIEW_DEPTH].format == GE_VRAM_VIEW_DEPTH16, "vram_view_sources",
           "a GE-local ZBP folds onto VRAM; without ZBW the depth stride is FBW; DEPTH16");
    state->zbp = 0x44110000u;
    state->zbw = 256u;
    ge_vram_view_sources(0, 0, 0, 0, &src);
    expect(src.window[GE_VRAM_VIEW_DEPTH].addr == 0x04110000u &&
           src.window[GE_VRAM_VIEW_DEPTH].stride == 256u, "vram_view_sources",
           "an uncached ZBP folds onto VRAM and ZBW is the depth stride");
    state->fbw = 0u;
    state->zbw = 0u;
    ge_vram_view_sources(0, 0, 0, 0, &src);
    expect(!src.present[GE_VRAM_VIEW_DRAW] && src.window[GE_VRAM_VIEW_DEPTH].stride == 512u,
           "vram_view_sources", "no FBW: no draw target, and the depth stride is 512");

    state->tex_addr = base + 0x200u;
    state->tex_w = 2;
    state->tex_h = 1;
    state->tex_bufw = 0u;
    state->tex_fmt = 5u;
    state->tex_swizzle = 1;
    ge_vram_view_sources(0, 0, 0, 0, &src);
    expect(src.present[GE_VRAM_VIEW_TEXTURE] && src.window[GE_VRAM_VIEW_TEXTURE].addr == base + 0x200u &&
           src.window[GE_VRAM_VIEW_TEXTURE].stride == 2u &&
           src.window[GE_VRAM_VIEW_TEXTURE].width == 2u &&
           src.window[GE_VRAM_VIEW_TEXTURE].height == 1u &&
           src.window[GE_VRAM_VIEW_TEXTURE].format == 5u && src.texture_swizzled,
           "vram_view_sources", "the texture is its address, buffer width (else width), size, PSM "
           "and swizzle");
    state->tex_bufw = 8u;
    ge_vram_view_sources(0, 0, 0, 0, &src);
    expect(src.window[GE_VRAM_VIEW_TEXTURE].stride == 8u &&
           src.window[GE_VRAM_VIEW_TEXTURE].width == 2u, "vram_view_sources",
           "a texture's buffer width, when set, is its stride and its width stays its own");

    /* The decode: a 5551 pixel with alpha clear shows opaque, sized as the window. */
    {
        const uint16_t clear_alpha = 0x7C00u;
        const GeVramWindow window = { base + 0x100u, 1u, 1u, 1u, 1u };
        memcpy(SR_HOST(base + 0x100u), &clear_alpha, 2u);
        expect(ge_vram_view_decode(0, &window, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
               out[0] == 0xFFFF0000u && w == 1u && h == 1u, "vram_view_sources",
               "a decoded window is opaque and sized as asked");
        const GeVramWindow wide = { base, 4u, 3u, 3u, 0u };
        memset(out, 0xA5, sizeof out);
        expect(ge_vram_view_decode(0, &wide, out, 8u, &w, &h) == GE_VRAM_VIEW_NO_ROOM &&
               out[0] == 0xA5A5A5A5u && w == 0u && h == 0u, "vram_view_sources",
               "a window larger than the buffer is refused and writes nothing");
        const GeVramWindow outside = { 0xFFFFF000u, 4u, 1u, 1u, 3u };
        expect(ge_vram_view_decode(0, &outside, out, 8u, &w, &h) == GE_VRAM_VIEW_UNREADABLE &&
               out[0] == 0xA5A5A5A5u, "vram_view_sources", "an unreadable window is refused");
    }
    {
        uint32_t texels[2] = {0x00223344u, 0x55667788u};
        memcpy(SR_HOST(base + 0x200u), texels, sizeof texels);
        state->tex_fmt = 3u;
        state->tex_swizzle = 0;
        state->tex_bufw = 2u;
        expect(ge_vram_view_decode(1, NULL, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
               out[0] == 0xFF223344u && out[1] == 0xFF667788u && w == 2u && h == 1u,
               "vram_view_sources", "the bound texture decodes opaque at its own size");
        g_ge_capture_active = 1;
        expect(ge_vram_view_decode(1, NULL, out, 8u, &w, &h) == GE_VRAM_VIEW_TEXTURE_REFUSED,
               "vram_view_sources", "no texture is decoded while a GE capture runs");
        g_ge_capture_active = 0;
    }
    *state = saved;
    printf("VRAM_VIEW sources cases=13\n");
}

/* The VRAM viewer's Capture row (#314): ge_vramdump_write records each capture's VBLANK and
 * the viewer's sources at that present, and ge_vram_capture_decode shows a window from the
 * image the capture wrote, not from VRAM now. Captures go to `dir` and are removed after. */
static void capture_file(char *path, size_t size, const char *dir, uint32_t vblank,
                         const char *ext) {
    snprintf(path, size, "%s/vram_%" PRIu32 ".%s", dir, vblank, ext);
}

static void test_ge_vram_capture(const char *dir) {
    static const uint32_t first = 900001u, second = 900002u;
    GeState *state = ge_state_ptr();
    GeState saved = *state;
    GeVramSources src;
    uint32_t out[8], w = 99u, h = 99u, vblank = 0u;
    const uint32_t display_px = 0x00112233u, live_px = 0x00FFFFFFu;
    const uint16_t depth_z = 0xAB00u;
    const uint32_t texels[2] = {0x80405060u, 0x01020304u};
    char bin[1024], json[1024];
    const GeVramWindow display = { 0x44000000u, 512u, 1u, 1u, 3u };
    const GeVramWindow depth = { 0x04110000u, 512u, 1u, 1u, GE_VRAM_VIEW_DEPTH16 };
    const GeVramWindow texture = { 0x041C0200u, 2u, 2u, 1u, 3u };

    expect(ge_vram_capture_count() == 0u && !ge_vram_capture_info(0u, &vblank, &src) &&
           ge_vram_capture_decode(0u, 0, &display, out, 8u, &w, &h) == GE_VRAM_VIEW_CAPTURE_LOST,
           "vram_capture", "before any capture there is none to show");

    memset(state, 0, sizeof(*state));
    state->fbp = 0x00044000u;
    state->fbw = 512u;
    state->fbfmt = 1u;
    state->zbp = 0x00110000u;
    state->tex_addr = texture.addr;
    state->tex_w = 2;
    state->tex_h = 1;
    state->tex_bufw = 2u;
    state->tex_fmt = 3u;
    memcpy(SR_HOST(0x04000000u), &display_px, 4u);
    /* The GE stores depth pixel (x, y) at (zbp + 2 * (y * zbw + x)) ^ 0x2040 (measured on a
     * PSP-3000, PSP-VRAM-MIRROR-001), so pixel (0, 0) of this surface sits at 0x04112040. The
     * word at the linear address holds a different value: a decoder that read the surface
     * linearly would show it. */
    memcpy(SR_HOST(0x04110000u ^ 0x2040u), &depth_z, 2u);
    {
        const uint16_t linear_z = 0x1100u;
        memcpy(SR_HOST(0x04110000u), &linear_z, 2u);
    }
    memcpy(SR_HOST(texture.addr), texels, sizeof texels);
    expect(ge_vram_view_decode(0, &depth, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFFABABABu, "vram_capture",
           "the live depth view reads each pixel where the GE stored it, not linearly");
    expect(ge_vramdump_write(dir, first, 0x44000000u, 512u, 3u) == 1,
           "vram_capture", "the capture is written");
    expect(ge_vram_capture_count() == 1u && ge_vram_capture_info(0u, &vblank, &src) &&
           vblank == first && src.present[GE_VRAM_VIEW_DISPLAY] &&
           src.window[GE_VRAM_VIEW_DISPLAY].addr == 0x44000000u &&
           src.window[GE_VRAM_VIEW_DISPLAY].format == 3u &&
           src.window[GE_VRAM_VIEW_DRAW].addr == 0x04044000u &&
           src.window[GE_VRAM_VIEW_DEPTH].addr == 0x04110000u &&
           src.present[GE_VRAM_VIEW_TEXTURE] && !src.texture_swizzled,
           "vram_capture", "the capture records its VBLANK and the sources at its present");

    /* The game runs on: VRAM and the GE state change after the capture. */
    memcpy(SR_HOST(0x04000000u), &live_px, 4u);
    memset(SR_HOST(0x04110000u ^ 0x2040u), 0, 2u);
    memset(SR_HOST(texture.addr), 0, sizeof texels);
    state->fbp = 0x00088000u;
    expect(ge_vram_capture_info(0u, NULL, &src) &&
           src.window[GE_VRAM_VIEW_DRAW].addr == 0x04044000u,
           "vram_capture", "a capture's sources stay those of its present");
    expect(ge_vram_view_decode(0, &display, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFFFFFFFFu, "vram_capture", "VRAM now holds the new pixel");
    expect(ge_vram_capture_decode(0u, 0, &display, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFF112233u && w == 1u && h == 1u,
           "vram_capture", "the capture shows the pixel it captured, opaque, uncached view folded");
    expect(ge_vram_capture_decode(0u, 0, &depth, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFFABABABu, "vram_capture",
           "a captured depth buffer decodes as DEPTH16, each pixel where the GE stored it");
    expect(ge_vram_capture_decode(0u, 1, &texture, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFF405060u && out[1] == 0xFF020304u && w == 2u && h == 1u,
           "vram_capture", "a captured linear 8888 texture decodes from the image");

    {
        const GeVramWindow clut = { texture.addr, 2u, 2u, 1u, 5u };
        const GeVramWindow past_end = { 0x041FFFFCu, 4u, 4u, 1u, 3u };
        const GeVramWindow main_ram = { 0x08800000u, 4u, 1u, 1u, 3u };
        const GeVramWindow wide = { 0x04000000u, 4u, 3u, 3u, 0u };
        memset(out, 0xA5, sizeof out);
        expect(ge_vram_capture_decode(0u, 1, &clut, out, 8u, &w, &h) ==
                   GE_VRAM_VIEW_CAPTURE_TEXTURE && out[0] == 0xA5A5A5A5u,
               "vram_capture", "a captured palette texture is refused, for nk_cli vram");
        expect(ge_vram_capture_decode(0u, 0, &past_end, out, 8u, &w, &h) ==
                   GE_VRAM_VIEW_UNREADABLE &&
               ge_vram_capture_decode(0u, 0, &main_ram, out, 8u, &w, &h) ==
                   GE_VRAM_VIEW_UNREADABLE &&
               out[0] == 0xA5A5A5A5u && w == 0u && h == 0u,
               "vram_capture", "a window not wholly inside the captured VRAM is refused");
        expect(ge_vram_capture_decode(0u, 0, &wide, out, 8u, &w, &h) == GE_VRAM_VIEW_NO_ROOM &&
               ge_vram_capture_decode(1u, 0, &display, out, 8u, &w, &h) ==
                   GE_VRAM_VIEW_CAPTURE_LOST && out[0] == 0xA5A5A5A5u,
               "vram_capture", "no room, or no such capture, is refused");
    }

    /* PSP-GE-DEPTHMAP-001: 8888 pixel 16 lies at offset 0x2000. */
    state->fbfmt = 3u;
    const GeVramWindow pixel = { 0x04110020u, 512u, 1u, 1u, GE_VRAM_VIEW_DEPTH16 };
    memcpy(SR_HOST(0x04112000u), &depth_z, 2u);
    expect(ge_vram_view_decode(0, &pixel, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFFABABABu, "vram_capture", "live 8888 depth pixel 16");
    state->tex_swizzle = 1;
    expect(ge_vramdump_write(dir, second, 0x44000000u, 512u, 3u) == 1 &&
           ge_vram_capture_count() == 2u && ge_vram_capture_info(1u, &vblank, &src) &&
           vblank == second && src.texture_swizzled &&
           ge_vram_capture_decode(1u, 1, &texture, out, 8u, &w, &h) == GE_VRAM_VIEW_CAPTURE_TEXTURE &&
           ge_vram_capture_decode(1u, 0, &display, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFFFFFFFFu,
           "vram_capture", "captures are kept in order; a swizzled texture is refused");

    capture_file(json, sizeof json, dir, second, "json");
    {
        char text[16384];   /* The palette alone takes 4096 hex digits before surfaces. */
        FILE *file = fopen(json, "rb");
        size_t n = file ? fread(text, 1u, sizeof text - 1u, file) : 0u;
        if (file) fclose(file);
        text[n] = 0;
        const char *surface = strstr(text, "\"name\":\"depth_buffer\"");
        expect(surface && strstr(surface, "\"addr\":\"0x04110000\"") &&
               strstr(surface, "\"depth_8888\":true"), "vram_capture", "the dump names the 8888 depth layout");
    }
    state->fbfmt = 1u;
    expect(ge_vram_capture_decode(1u, 0, &pixel, out, 8u, &w, &h) == GE_VRAM_VIEW_SHOWN &&
           out[0] == 0xFFABABABu, "vram_capture", "captured depth keeps its picture format");

    /* A capture file changed or removed since it was written is refused, not shown. */
    capture_file(bin, sizeof bin, dir, first, "bin");
    {
        FILE *file = fopen(bin, "r+b");
        int changed = file != NULL && fseek(file, 0x100L, SEEK_SET) == 0 && fputc(0x5A, file) != EOF;
        if (file) changed = fclose(file) == 0 && changed;
        expect(changed && ge_vram_capture_decode(0u, 0, &display, out, 8u, &w, &h) ==
                              GE_VRAM_VIEW_CAPTURE_LOST,
               "vram_capture", "a changed capture file is refused");
    }
    /* One that grew past the captured 2 MiB is refused too, though it starts with the image. */
    capture_file(bin, sizeof bin, dir, second, "bin");
    {
        FILE *file = fopen(bin, "ab");
        int grown = file != NULL && fputc(0x00, file) != EOF;
        if (file) grown = fclose(file) == 0 && grown;
        expect(grown && ge_vram_capture_decode(1u, 0, &display, out, 8u, &w, &h) ==
                            GE_VRAM_VIEW_CAPTURE_LOST,
               "vram_capture", "a capture file that grew is refused");
    }
    for (uint32_t v = first; v <= second; v++) {
        capture_file(bin, sizeof bin, dir, v, "bin");
        capture_file(json, sizeof json, dir, v, "json");
        remove(bin);
        remove(json);
    }
    expect(ge_vram_capture_decode(1u, 0, &display, out, 8u, &w, &h) == GE_VRAM_VIEW_CAPTURE_LOST,
           "vram_capture", "a removed capture file is refused");
    *state = saved;
    printf("VRAM_CAPTURE cases=15\n");
}

static void test_ge_bounding_box_branch(void) {
    /* Transform-mode boxes under emit_setup's perspective (w = -z) and 480x272 viewport. */
    s_vtx = BBOX_VERTS;
    uint32_t box_on = s_vtx;                           /* centre of the screen */
    for (int i = 0; i < 8; i++)
        vtx((i & 1) ? 0.4f : -0.4f, (i & 2) ? 0.4f : -0.4f, (i & 4) ? -6.0f : FRONT);
    uint32_t box_right = s_vtx;                        /* right after box_on: x >= 520 */
    for (int i = 0; i < 8; i++)
        vtx((i & 1) ? 9.0f : 7.0f, (i & 2) ? 0.4f : -0.4f, (i & 4) ? -6.0f : FRONT);
    uint32_t box_above = s_vtx;                        /* y < -20 */
    for (int i = 0; i < 8; i++)
        vtx((i & 1) ? 0.4f : -0.4f, (i & 2) ? 9.0f : 7.0f, (i & 4) ? -6.0f : FRONT);
    uint32_t box_spans = s_vtx;                        /* beyond the left AND right edges */
    for (int i = 0; i < 8; i++)
        vtx((i & 1) ? 9.0f : -9.0f, (i & 2) ? 0.4f : -0.4f, (i & 4) ? -6.0f : FRONT);
    /* box_right with one corner behind the eye (w = -1) whose projection also lands right of
     * the screen (x -9 / w -1): only the w test keeps this box visible. */
    uint32_t box_behind = s_vtx;
    for (int i = 0; i < 8; i++)
        vtx(i == 7 ? -9.0f : ((i & 1) ? 9.0f : 7.0f), (i & 2) ? 0.4f : -0.4f,
            i == 7 ? BEHIND : FRONT);
    for (uint8_t i = 0; i < 8u; i++) {                 /* 8-bit indices of box_right's corners */
        uint8_t index = (uint8_t)(8u + i);
        memcpy(SR_HOST(BBOX_INDICES + i), &index, 1);
    }
    uint32_t sprite_a = BBOX_SPRITES;
    uint32_t v = depth_test_vertex(sprite_a, 10u, 10u, 0u, BBOX_RED);
    v = depth_test_vertex(v, 14u, 14u, 0u, BBOX_RED);
    uint32_t sprite_b = v;
    v = depth_test_vertex(v, 30u, 10u, 0u, BBOX_GREEN);
    v = depth_test_vertex(v, 34u, 14u, 0u, BBOX_GREEN);
    uint32_t box_through = v;                          /* through-mode corners at x = 600 */
    v = depth_test_vertex(v, 600u, 10u, 0u, BBOX_RED);
    (void)depth_test_vertex(v, 610u, 20u, 0u, BBOX_RED);

    const BboxCase cases[] = {
        /* Documented: a box with a vertex in view runs the object; a box wholly outside the
         * scissor region skips it. */
        { "onscreen",  VT_TRANSFORM, box_on,     8, 0, 0, 0 },
        { "right",     VT_TRANSFORM, box_right,  8, 0, 0, 1 },
        /* A fresh list without BOUNDINGBOX does not inherit the previous list's result. */
        { "no_box",    VT_TRANSFORM, box_on,    -1, 0, 0, 0 },
        { "above",     VT_TRANSFORM, box_above,  8, 0, 0, 1 },
        { "scissor",   VT_TRANSFORM, box_on,     8, 1, 0, 1 },
        { "partial",   VT_TRANSFORM, box_on,    16, 0, 0, 0 },   /* box_on then box_right */
        { "indexed",   VT_TRANSFORM | VT_INDEX8, box_on, 8, 0, 0, 1 },
        { "stalled",   VT_TRANSFORM, box_right,  8, 0, 1, 1 },
        { "zero",      VT_TRANSFORM, box_right,  0, 0, 0, 1 },
        /* UNMEASURED on the PSP, so the object runs (the behaviour before BJUMP was
         * emulated): no single edge, a corner behind the eye, through mode. */
        { "spans",     VT_TRANSFORM, box_spans,  8, 0, 0, 0 },
        { "behind",    VT_TRANSFORM, box_behind, 8, 0, 0, 0 },
        { "through",   BBOX_THROUGH16, box_through, 2, 0, 0, 0 },
        /* Vertices past the end of guest memory: no test is possible, so the object runs. */
        { "outside",   VT_TRANSFORM, 0x0BFFFFF0u, 8, 0, 0, 0 },
    };

    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = hook_tri; hooks.sprite = hook_sprite; hooks.line = hook_line;
    hooks.point = hook_point; hooks.flush = hook_flush; hooks.vram_dirty = hook_vram_dirty;
    for (int hooked = 0; hooked < 2; hooked++) {
        ge_set_gpu_hooks(hooked ? &hooks : NULL);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            const BboxCase *c = &cases[i];
            char scenario[64];
            snprintf(scenario, sizeof scenario, "bbox_%s_%s", c->name,
                     hooked ? "gpu_hooks" : "software");
            uint32_t bjump = build_bbox_list(c, sprite_a, sprite_b);
            static const unsigned xs[2] = { 11u, 31u };
            for (unsigned k = 0; k < 2u; k++) {
                MEM_W32(bbox_px(BBOX_FB_A, xs[k], 11u), BBOX_SENTINEL);
                MEM_W32(bbox_px(BBOX_FB_B, xs[k], 11u), BBOX_SENTINEL);
            }
            unsigned hook_prims = s_hook_prims;
            uint32_t next = LIST_BBOX;
            int resume = 0;
            if (c->stall) {
                g_ge_stall_addr = bjump;
                next = ge_run_list(next, 0);
                g_ge_stall_addr = 0;
                expect(next == bjump, scenario, "list did not stall on the BJUMP word");
                resume = 1;
            }
            expect(ge_run_list(next, resume) == 0, scenario,
                   "list did not reach END (PC, call stack or offset lost)");
            unsigned long prims = c->skip ? 1ul : 2ul;
            expect(g_ge_prim_count == prims, scenario,
                   c->skip ? "BJUMP did not skip the object's PRIM"
                           : "the object's PRIM did not run");
            if (hooked) {
                expect(s_hook_prims - hook_prims == (unsigned)prims, scenario,
                       "GPU hooks did not receive the same primitives");
            } else if (c->skip) {
                expect(MEM_R32(bbox_px(BBOX_FB_A, 11u, 11u)) == BBOX_SENTINEL, scenario,
                       "skipped sprite A was drawn");
                expect(MEM_R32(bbox_px(BBOX_FB_A, 31u, 11u)) == BBOX_GREEN &&
                       MEM_R32(bbox_px(BBOX_FB_B, 31u, 11u)) == BBOX_SENTINEL, scenario,
                       "skipped FRAMEBUFPTR changed the target of sprite B");
            } else {
                expect(MEM_R32(bbox_px(BBOX_FB_A, 11u, 11u)) == BBOX_RED, scenario,
                       "sprite A was not drawn");
                expect(MEM_R32(bbox_px(BBOX_FB_B, 31u, 11u)) == BBOX_GREEN &&
                       MEM_R32(bbox_px(BBOX_FB_A, 31u, 11u)) == BBOX_SENTINEL, scenario,
                       "FRAMEBUFPTR in the object did not move sprite B");
            }
        }
    }
    ge_set_gpu_hooks(NULL);
    printf("BBOX cases=%u (software and GPU hooks)\n", (unsigned)(sizeof cases / sizeof cases[0]));
}

/* The rows of the public PSP recordings pspautotests gpu/bounding count.expected and
 * planes.expected (#5778), each under its own name: the box, then a BJUMP past a red sprite. */
#define BBOX_REC_VERTS  0x08700000u          /* up to 0xFFFF positions of three floats */

static void bbox_rec_vertex(uint32_t i, float x, float y, float z) {
    const float p[3] = { x, y, z };
    memcpy(SR_HOST(BBOX_REC_VERTS + i * 12u), p, sizeof p);
}

/* `proj` NULL keeps emit_setup's perspective. */
static void bbox_rec_run(const char *group, const char *row, const float *proj, int clip,
                         uint32_t count, int skip) {
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = hook_tri; hooks.sprite = hook_sprite; hooks.line = hook_line;
    hooks.point = hook_point; hooks.flush = hook_flush; hooks.vram_dirty = hook_vram_dirty;
    for (int hooked = 0; hooked < 2; hooked++) {
        char name[128];
        snprintf(name, sizeof name, "bbox_%s[%s] %s", group, row, hooked ? "gpu_hooks" : "software");
        s_pc = LIST_BBOX;
        emit_setup();
        W(0x9C, BBOX_FB_A & 0xFFFFFFu); W(0x9D, 512u); W(0xD2, 3u);
        W(0x1D, 0); W(0x1F, 0); W(0x20, 0); W(0x21, 0); W(0x22, 0);   /* cull, fog, dither, */
        W(0x24, 0); W(0x27, 0); W(0x28, 0); W(0xD3, 0);               /* blend, tests, logic op, */
        W(0xE8, 0); W(0xE9, 0);                                       /* clear mode, masks off */
        if (proj) matrix(0x3E, 0x3F, proj, 16);
        W(0x1C, clip ? 1u : 0u);
        W(0x12, 3u << 7);
        W(0x10, (BBOX_REC_VERTS >> 8) & 0x0F0000u);
        W(0x01, BBOX_REC_VERTS & 0xFFFFFFu);
        W(0x07, count);
        W(0x09, (s_pc + 16u) & 0xFFFFFFu);                            /* BJUMP past the PRIM */
        W(0x12, BBOX_THROUGH16);
        prim(6u, 2u, BBOX_SPRITES);
        W(0x0F, 0); W(0x0C, 0);
        MEM_W32(bbox_px(BBOX_FB_A, 11u, 11u), BBOX_SENTINEL);
        ge_set_gpu_hooks(hooked ? &hooks : NULL);
        unsigned hook_prims = s_hook_prims;
        expect(ge_run_list(LIST_BBOX, 0) == 0, name, "list did not reach END");
        expect(g_ge_prim_count == (skip ? 0ul : 1ul), name,
               skip ? "the object of a box that is not visible ran"
                    : "the object of a visible box was skipped");
        if (hooked)
            expect(s_hook_prims - hook_prims == (skip ? 0u : 1u), name,
                   "GPU hooks did not receive the same primitives");
        else
            expect(MEM_R32(bbox_px(BBOX_FB_A, 11u, 11u)) == (skip ? BBOX_SENTINEL : BBOX_RED), name,
                   "the object's pixel does not match the box's answer");
    }
    ge_set_gpu_hooks(NULL);
}

static void test_ge_bounding_box_recordings(void) {
    uint32_t v = depth_test_vertex(BBOX_SPRITES, 10u, 10u, 0u, BBOX_RED);
    (void)depth_test_vertex(v, 14u, 14u, 0u, BBOX_RED);

    /* count.expected: `count` vertices at the centre of the screen (inside) or at -999 on every
     * axis, `swapped` of them from `from` on the other way round. */
    static const struct { const char *row; uint32_t count; int inside; uint32_t from, swapped; int skip; } counts[] = {
        { "Single inside", 1u, 1, 0u, 0u, 0 },
        { "Single outside", 1u, 0, 0u, 0u, 1 },
        { "Zero", 0u, 1, 0u, 0u, 1 },
        { "0x100 inside", 0x100u, 1, 0u, 0u, 0 },
        { "0x100 outside", 0x100u, 0, 0u, 0u, 1 },
        { "0x1000 inside", 0x1000u, 1, 0u, 0u, 0 },
        { "0x1000 outside", 0x1000u, 0, 0u, 0u, 1 },
        { "0xFFFF inside", 0xFFFFu, 1, 0u, 0u, 0 },
        { "0xFFFF outside", 0xFFFFu, 0, 0u, 0u, 1 },
        { "0x10000 inside", 0x10000u, 1, 0u, 0u, 1 },
        { "0x10000 outside", 0x10000u, 0, 0u, 0u, 1 },
        { "0x10100 inside", 0x10100u, 1, 0u, 0u, 0 },
        { "0x10100 outside", 0x10100u, 0, 0u, 0u, 1 },
        { "0xFF outside, 0xFF00 inside", 0xFFFFu, 0, 0xFFu, 0xFF00u, 0 },
        { "0x100 outside, 0xFEFF inside", 0xFFFFu, 0, 0x100u, 0xFEFFu, 0 },
        { "0x101 outside, 0xFEFE inside", 0xFFFFu, 0, 0x101u, 0xFEFEu, 0 },
        { "0xE00 outside, 0x100 inside, 0x100 outside", 0x1000u, 0, 0xE00u, 0x100u, 0 },
        { "0xE00 outside, 1 inside, 0x1FF outside", 0x1000u, 0, 0xE00u, 1u, 0 },
        { "0xEFF outside, 1 inside, 0x100 outside", 0x1000u, 0, 0xEFFu, 1u, 0 },
        { "0xF00 outside, 1 inside, 0xFF outside", 0x1000u, 0, 0xF00u, 1u, 1 },
        { "0x1E00 outside, 0x100 inside, 0x100 outside", 0x2000u, 0, 0x1E00u, 0x100u, 0 },
        { "0x1DFF outside, 1 inside, 0x200 outside", 0x2000u, 0, 0x1DFFu, 1u, 1 },
        { "0x1E00 outside, 1 inside, 0x1FF outside", 0x2000u, 0, 0x1E00u, 1u, 0 },
        { "0x1EFF outside, 1 inside, 0x100 outside", 0x2000u, 0, 0x1EFFu, 1u, 0 },
        { "0x1F00 outside, 1 inside, 0xFF outside", 0x2000u, 0, 0x1F00u, 1u, 1 },
        { "0x100 inside, last outside", 0x100u, 1, 0xFFu, 1u, 0 },
        { "0x100 outside, last inside", 0x100u, 0, 0xFFu, 1u, 0 },
        { "0x101 inside, last outside", 0x101u, 1, 0x100u, 1u, 0 },
        { "0x101 outside, last inside", 0x101u, 0, 0x100u, 1u, 1 },
        { "1 inside, 0x100 outside", 0x101u, 1, 1u, 0x100u, 0 },
        { "1 outside, 0x100 inside", 0x101u, 0, 1u, 0x100u, 1 },
        { "0xFFFF inside, last outside", 0xFFFFu, 1, 0xFFFEu, 1u, 0 },
        { "0xFFFF outside, last inside", 0xFFFFu, 0, 0xFFFEu, 1u, 1 },
        /* The names of these two say the reverse of what the recorded program sent: one vertex
         * outside, all others inside. */
        { "0xFDFE outside, 1 inside, 0x200 outside", 0xFFFFu, 1, 0xFDFEu, 1u, 0 },
        { "0xFDFF outside, 1 inside, 0x1FF outside", 0xFFFFu, 1, 0xFDFFu, 1u, 0 },
    };
    float proj[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    for (size_t k = 0; k < sizeof counts / sizeof counts[0]; k++) {
        /* The program's array holds as many vertices as the count it names, 0x10000 included. */
        for (uint32_t i = 0; i < counts[k].count; i++) {
            int swap = i >= counts[k].from && i - counts[k].from < counts[k].swapped;
            float p = counts[k].inside != swap ? 0.0f : -999.0f;
            bbox_rec_vertex(i, p, p, p);
        }
        bbox_rec_run("count", counts[k].row, proj, 1, counts[k].count, counts[k].skip);
    }

    /* planes.expected: one vertex at (1, 1, 1) and an identity projection with one diagonal entry
     * changed. */
    static const struct { const char *row; int axis; float value; int clip; int skip; } planes[] = {
        { "X outside negative", 0, -1.01f, 1, 1 },
        { "X inside negative", 0, -1.0f, 1, 0 },
        { "X inside positive", 0, 1.0f, 1, 0 },
        { "X outside positive", 0, 1.01f, 1, 1 },
        { "Y outside negative", 1, -1.01f, 1, 1 },
        { "Y inside negative", 1, -1.0f, 1, 0 },
        { "Y inside positive", 1, 1.0f, 1, 0 },
        { "Y outside positive", 1, 1.01f, 1, 1 },
        { "Z outside negative, clamp", 2, -1.01f, 1, 1 },
        { "Z inside negative, clamp", 2, -1.0f, 1, 0 },
        { "Z inside positive, clamp", 2, 1.0f, 1, 0 },
        { "Z outside positive, clamp", 2, 1.01f, 1, 1 },
        { "Z inside very negative, noclamp", 2, -65535.999f, 0, 0 },
        { "Z inside negative, noclamp", 2, -1.0f, 0, 0 },
        { "Z inside positive, noclamp", 2, 1.0f, 0, 0 },
        { "Z inside very positive, noclamp", 2, 65535.999f, 0, 0 },
        { "W outside negative", 3, -0.01f, 1, 1 },
        { "W inside negative", 3, -0.0f, 1, 1 },
        { "W inside positive", 3, 1.0f, 1, 0 },
        { "W inside very positive", 3, 65535.999f, 1, 0 },
    };
    for (size_t k = 0; k < sizeof planes / sizeof planes[0]; k++) {
        bbox_rec_vertex(0u, 1.0f, 1.0f, 1.0f);
        proj[planes[k].axis * 5] = planes[k].value;
        bbox_rec_run("planes", planes[k].row, proj, planes[k].clip, 1u, planes[k].skip);
        proj[planes[k].axis * 5] = 1.0f;
    }

    /* Not in the recordings: whole boxes under a perspective with near 1 and far 100, half of the
     * corners at depth `a` and half at depth `b`. A box is skipped only when all of it is past one
     * plane, and never on a case the recordings leave open. */
    static const struct { const char *name; float a, b; int clip; int skip; } boxes[] = {
        { "past-far", -110.0f, -120.0f, 1, 1 },
        { "past-far-clip-off", -110.0f, -120.0f, 0, 0 },
        { "across-far", -90.0f, -120.0f, 1, 0 },
        { "before-near", -0.2f, -0.8f, 1, 1 },
        { "before-near-clip-off", -0.2f, -0.8f, 0, 0 },
        { "across-near", -0.5f, -2.0f, 1, 0 },
        { "near-to-far", -0.5f, -120.0f, 1, 0 },
        { "around-camera", 5.0f, -5.0f, 1, 0 },
        { "behind-camera", 5.0f, 6.0f, 1, 1 },
        { "behind-camera-clip-off", 5.0f, 6.0f, 0, 0 },
    };
    for (size_t k = 0; k < sizeof boxes / sizeof boxes[0]; k++) {
        for (uint32_t i = 0; i < 8u; i++)
            bbox_rec_vertex(i, (i & 1u) ? 0.1f : -0.1f, (i & 2u) ? 0.1f : -0.1f,
                            (i & 4u) ? boxes[k].b : boxes[k].a);
        bbox_rec_run("whole", boxes[k].name, NULL, boxes[k].clip, 8u, boxes[k].skip);
    }
    printf("BBOX_RECORDINGS count=%u planes=%u whole=%u (software and GPU hooks)\n",
           (unsigned)(sizeof counts / sizeof counts[0]), (unsigned)(sizeof planes / sizeof planes[0]),
           (unsigned)(sizeof boxes / sizeof boxes[0]));
}

/* #5690: BOUNDINGBOX uses up its vertices as a draw does. Each row is one box and how far a PSP moved
 * VADDR and IADDR over it (pspautotests gpu/bounding/vertexaddr.expected); then a box and a sprite
 * share one vertex array with VADDR set once, and the sprite is drawn from the vertices after the
 * box's. */
static void test_ge_bounding_box_advance(void) {
    static const struct { const char *name; uint32_t vtype; uint32_t count, vertices, indices; } cases[] = {
        {"float", 3u << 7, 1u, 12u, 0u},
        {"s16", 2u << 7, 1u, 6u, 0u},
        {"s8", 1u << 7, 1u, 3u, 0u},
        {"through", (3u << 7) | (1u << 23), 1u, 12u, 0u},
        {"normal-texcoord-s8", (1u << 7) | (1u << 5) | 1u, 1u, 8u, 0u},
        {"weights-8", 3u | (7u << 2) | (3u << 5) | (3u << 7) | (3u << 9) | (7u << 14), 1u, 68u, 0u},
        {"morphs-8", 3u | (7u << 2) | (3u << 5) | (3u << 7) | (3u << 9) | (7u << 18), 1u, 320u, 0u},
        {"weights-and-morphs", 3u | (7u << 2) | (3u << 5) | (3u << 7) | (3u << 9) | (7u << 14) | (7u << 18), 1u,
         544u, 0u},
        {"index16", (3u << 7) | (2u << 11), 64u, 0u, 128u},
        {"index8", (3u << 7) | (1u << 11), 64u, 0u, 64u},
        {"index32", (3u << 7) | (3u << 11), 64u, 0u, 256u},
    };
    memset(SR_HOST(BBOX_VERTS), 0, 0x400u);
    memset(SR_HOST(BBOX_INDICES), 0, 0x100u);
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        char name[64];
        snprintf(name, sizeof name, "bbox_advance[%s]", cases[k].name);
        s_pc = LIST_BBOX;
        emit_setup();
        W(0x12, cases[k].vtype);
        W(0x01, BBOX_VERTS & 0xFFFFFFu);
        W(0x02, BBOX_INDICES & 0xFFFFFFu);
        W(0x07, cases[k].count);
        W(0x0F, 0); W(0x0C, 0);
        run_list(LIST_BBOX, name);
        const GeState *g = ge_state_ptr();
        if (g->vaddr != BBOX_VERTS + cases[k].vertices || g->iaddr != BBOX_INDICES + cases[k].indices) {
            fprintf(stderr, "%s: VADDR moved by %d and IADDR by %d, recorded %u and %u\n", name,
                    (int)(g->vaddr - BBOX_VERTS), (int)(g->iaddr - BBOX_INDICES), cases[k].vertices, cases[k].indices);
            expect(0, name, "BOUNDINGBOX did not use up its vertices as a PSP does");
        }
    }

    uint32_t v = depth_test_vertex(BBOX_SPRITES, 10u, 10u, 0u, BBOX_RED);   /* the box */
    v = depth_test_vertex(v, 14u, 14u, 0u, BBOX_RED);
    v = depth_test_vertex(v, 30u, 10u, 0u, BBOX_GREEN);                     /* the object */
    (void)depth_test_vertex(v, 34u, 14u, 0u, BBOX_GREEN);
    MEM_W32(bbox_px(BBOX_FB_A, 11u, 11u), BBOX_SENTINEL);
    MEM_W32(bbox_px(BBOX_FB_A, 31u, 11u), BBOX_SENTINEL);
    s_pc = LIST_BBOX;
    emit_setup();
    W(0x9C, BBOX_FB_A & 0xFFFFFFu); W(0x9D, 512u); W(0xD2, 3u);
    W(0x21, 0); W(0x22, 0); W(0x24, 0); W(0x27, 0); W(0x28, 0); W(0xD3, 0); W(0xE8, 0); W(0xE9, 0);
    W(0x12, BBOX_THROUGH16);
    W(0x01, BBOX_SPRITES & 0xFFFFFFu);
    W(0x07, 2u);
    W(0x04, (6u << 16) | 2u);
    W(0x0F, 0); W(0x0C, 0);
    run_list(LIST_BBOX, "bbox_advance[draw]");
    expect(MEM_R32(bbox_px(BBOX_FB_A, 31u, 11u)) == BBOX_GREEN &&
           MEM_R32(bbox_px(BBOX_FB_A, 11u, 11u)) == BBOX_SENTINEL, "bbox_advance[draw]",
           "the draw after a box did not go on after the box's vertices");
}

/* ---- Render-state motion tap (#2081) on the production GE object ----
 *
 * One list on a display framebuffer with depth: a clear sprite, a triangle strip skinned by two
 * bones under fog and culling, an indexed flat-shaded quad, a through-mode sprite and a triangle
 * across the near plane; with MS_UNNAMED also the kinds the tap publishes no primitive for: a
 * line, a point, a Bezier patch and an immediate-mode triangle.
 *
 * The bar for the tap is that with no listener each of its sites in ge.c is a pointer test and
 * nothing else. So the list drawn with no listener, with one, and with none again must leave
 * byte-identical guest VRAM (colour), depth, GE state, profile counters (every counter on, on
 * this file's stepping clock, so one more clock read or count shows), frame counters and GE
 * clock, with the timing model off and on; and a listener that was removed is not called.
 *
 * With the listener (a MotionTapFrame, motion_tap.h) the store must hold the PRIMs, vertex
 * references, triangles and decisions ge.c produced. A backend stand-in that declines every
 * primitive, so the software rasterizer still draws it, must find the published primitive
 * during each call for a PRIM's triangle or sprite, and none during a call for the line, the
 * point, the patch's triangles or the immediate-mode triangle. Then two frames of
 * the list, with the bone, the quad's world matrix and the sprite moved, are matched by
 * motion_match, and the builder at t = 1 must give, bit for bit, what ge.c handed the
 * stand-in for frame B after the backend's vertex rule (the 28.4 snap, the flat-shading colour,
 * the sprite's floored corners). A frame B that also holds the patch (MS_PATCH, and drawn as
 * lines or points), or an immediate-mode triangle, line or point, cannot be built: the plan
 * refuses it as unknown. */
#define LIST_MOTION      0x08160000u
#define MOTION_VERTS     0x08168000u
#define MOTION_INDICES   0x0816C000u
#define MOTION_VRAM      0x04000000u
#define MOTION_VRAM_SIZE 0x00200000u
#define MOTION_ZBP       0x04110000u
#define MOTION_BG        0xff302010u
#define MOTION_CULL      0u          /* the face that keeps the strip's triangles */
enum {
    MS_UNNAMED = 1, MS_PATCH = 2, MS_IMMEDIATE = 4, MS_PATCH_LINES = 8, MS_PATCH_POINTS = 16, MS_IMM_LINE = 32,
    MS_IMM_POINT = 64, MS_SPRITE3D = 128
};

static uint32_t s_motion_vc;

/* col 8888 and a float position: 16 bytes. */
static void motion_vtx(uint32_t color, float x, float y, float z) {
    uint8_t *d = (uint8_t *)SR_HOST(s_motion_vc);
    const float pos[3] = { x, y, z };
    memcpy(d, &color, 4);
    memcpy(d + 4, pos, 12);
    s_motion_vc += 16u;
}

/* Two float weights before them: 24 bytes. */
static void motion_skin_vtx(float w1, uint32_t color, float x, float y, float z) {
    uint8_t *d = (uint8_t *)SR_HOST(s_motion_vc);
    const float w[2] = { 1.0f - w1, w1 }, pos[3] = { x, y, z };
    memcpy(d, w, 8);
    memcpy(d + 8, &color, 4);
    memcpy(d + 12, pos, 12);
    s_motion_vc += 24u;
}

/* What differs between frame 0 and frame 1: bone 1's translation, the quad's world x and the
 * sprite's x. Every value is a short binary fraction, so ge.c's sums are exact and the
 * expectations below can be too. */
static void motion_bone1(int frame, float t[3]) {
    t[0] = frame ? 0.25f : 0.125f;
    t[1] = frame ? 0.125f : 0.0f;
    t[2] = frame ? -0.125f : 0.0f;
}
static float motion_quad_tx(int frame) { return frame ? 0.25f : 0.125f; }
static float motion_sprite_dx(int frame) { return frame ? 2.5f : 0.0f; }
static float motion_sprite3d_dx(int frame) { return frame ? 0.05f : 0.0f; }

static void motion_strip_vertex(int i, float p[3], float *w1, uint32_t *color) {
    p[0] = -0.75f + 0.125f * (float)i;
    p[1] = (i & 1) ? 0.25f : 0.5f;
    p[2] = -0.5f + 0.125f * (float)i;
    *w1 = 0.125f * (float)i;
    *color = 0xff800000u | ((uint32_t)(255 - 40 * i) << 8) | (uint32_t)(40 * i);
}

static const float k_motion_quad[4][3] = {
    { 0.25f, -0.25f, 0.25f }, { 0.5f, -0.25f, 0.25f }, { 0.25f, -0.5f, 0.25f }, { 0.5f, -0.5f, 0.25f },
};
static const uint8_t k_motion_quad_index[6] = { 0, 1, 2, 2, 1, 3 };
static const uint32_t k_motion_quad_color[4] = { 0xff0000ffu, 0xff00ff00u, 0xffff0000u, 0xff00ffffu };

static void build_motion_list(int flags, int frame) {
    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float ident44[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const uint32_t plain = (7u << 2) | (3u << 7), through = plain | (1u << 23);
    const uint32_t skin = plain | (3u << 9) | (1u << 14);   /* two float weights */
    s_pc = LIST_MOTION;
    s_motion_vc = MOTION_VERTS;
    W(0x10, 0x080000u);                    /* BASE: vertices at 0x08xxxxxx */
    W(0x13, 0u);
    W(0x9C, MOTION_VRAM & 0x00FFFFFFu);
    W(0x9D, 512u);
    W(0xD2, 3u);
    W(0x9E, MOTION_ZBP & 0x00FFFFFFu);
    W(0x9F, 512u);
    W(0x15, 0u);
    W(0x16, (271u << 10) | 479u);
    W(0xD4, 0u);
    W(0xD5, (271u << 10) | 479u);
    W(0xD6, 0u);
    W(0xD7, 0xFFFFu);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) W(cmd, 0u);   /* every unit off */
    W(0x1C, 1u);                           /* CLIPENABLE: the near plane clips */
    W(0x50, 1u);                           /* gouraud */
    W(0xDE, 7u);                           /* ZTEST: greater or equal */
    W(0xE7, 0u);                           /* depth writes on */
    W(0xE8, 0u);
    W(0xE9, 0u);

    /* PRIM 0: the clear, colour, alpha and depth. */
    uint32_t at = s_motion_vc;
    motion_vtx(MOTION_BG, 0.0f, 0.0f, 0.0f);
    motion_vtx(MOTION_BG, 480.0f, 272.0f, 0.0f);
    W(0xD3, 0x701u);
    W(0x12, through);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | 2u);
    W(0xD3, 0u);

    /* Clip is the model position: identity matrices, w = 1. Clip x -1..1 is screen x 0..480,
     * clip y 1..-1 is screen y 0..272. */
    wide_matrix(0x3A, ident43, 12);
    wide_matrix(0x3C, ident43, 12);
    wide_matrix(0x3E, ident44, 16);
    W(0x42, f24(240.0f));
    W(0x43, f24(-136.0f));
    W(0x44, f24(-16001.0f));
    W(0x45, f24(2048.0f));
    W(0x46, f24(2048.0f));
    W(0x47, f24(32768.0f));
    W(0x4C, (2048u - 240u) << 4);
    W(0x4D, (2048u - 136u) << 4);
    W(0x23, 1u);                           /* ZTESTENABLE */

    /* PRIM 1: the skinned strip. Bone 0 is the identity, bone 1 a translation; fog ends inside
     * the strip, so some of its factors are saturated. */
    float bone[24], t[3];
    motion_bone1(frame, t);
    memcpy(bone, ident43, sizeof ident43);
    memcpy(bone + 12, ident43, sizeof ident43);
    memcpy(bone + 21, t, sizeof t);
    wide_matrix(0x2A, bone, 24);
    W(0x1F, 1u);
    W(0xCD, f24(0.25f));
    W(0xCE, f24(1.0f));
    W(0xCF, 0x00404040u);
    W(0x1D, 1u);
    W(0x9B, MOTION_CULL);
    at = s_motion_vc;
    for (int i = 0; i < 6; i++) {
        float p[3], w1;
        uint32_t color;
        motion_strip_vertex(i, p, &w1, &color);
        motion_skin_vtx(w1, color, p[0], p[1], p[2]);
    }
    W(0x12, skin);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (4u << 16) | 6u);
    W(0x1D, 0u);
    W(0x1F, 0u);

    /* PRIM 2: the quad, indexed and flat-shaded, moved by the world matrix. */
    float world[12];
    memcpy(world, ident43, sizeof world);
    world[9] = motion_quad_tx(frame);
    wide_matrix(0x3A, world, 12);
    W(0x50, 0u);
    at = s_motion_vc;
    for (int i = 0; i < 4; i++)
        motion_vtx(k_motion_quad_color[i], k_motion_quad[i][0], k_motion_quad[i][1], k_motion_quad[i][2]);
    memcpy(SR_HOST(MOTION_INDICES), k_motion_quad_index, sizeof k_motion_quad_index);
    W(0x12, plain | VT_INDEX8);
    W(0x01, at & 0x00FFFFFFu);
    W(0x02, MOTION_INDICES & 0x00FFFFFFu);
    W(0x04, (3u << 16) | 6u);
    W(0x50, 1u);
    wide_matrix(0x3A, ident43, 12);

    /* PRIM 3: the through-mode sprite, moved in its vertex data. */
    at = s_motion_vc;
    motion_vtx(0xff00a0f0u, 300.25f + motion_sprite_dx(frame), 20.5f, 9000.0f);
    motion_vtx(0xff10b0e0u, 340.75f + motion_sprite_dx(frame), 60.25f, 1000.0f);
    W(0x12, through);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (6u << 16) | 2u);

    /* PRIM 4: a triangle whose third vertex is behind the near plane (z + w < 0). */
    at = s_motion_vc;
    motion_vtx(0xffc0c0c0u, -0.5f, -0.5f, 0.0f);
    motion_vtx(0xffc0c0c0u, -0.25f, -0.5f, 0.0f);
    motion_vtx(0xffc0c0c0u, -0.375f, -0.25f, -3.0f);
    W(0x12, plain);
    W(0x01, at & 0x00FFFFFFu);
    W(0x04, (3u << 16) | 3u);

    if (flags & MS_SPRITE3D) {
        /* PRIM 5: two transform-mode sprites. The first is dropped on its first corner, which
         * lies off the GE's screen grid (clip x 10), and does not move. The second moves in its
         * vertex data; its corners differ in depth and colour, and its left one lies past the
         * screen's left edge, so with Fill on it is drawn again in the left wing. */
        at = s_motion_vc;
        motion_vtx(0xff2040ffu, 10.0f, 0.5f, 0.0f);
        motion_vtx(0xff2040ffu, 0.25f, 0.6f, 0.0f);
        motion_vtx(0xff80ff20u, -1.05f + motion_sprite3d_dx(frame), 0.75f, 0.25f);
        motion_vtx(0xff4010c0u, -0.75f + motion_sprite3d_dx(frame), 0.55f, -0.25f);
        W(0x12, plain);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (6u << 16) | 4u);
    }

    if (flags & (MS_UNNAMED | MS_PATCH | MS_PATCH_LINES | MS_PATCH_POINTS)) {
        const uint32_t patch_prim = (flags & MS_PATCH_LINES) ? 1u : (flags & MS_PATCH_POINTS) ? 2u : 0u;
        /* A 4x4 Bezier patch over clip x 0.625..0.8125, y 0.6875..0.875: triangles, no PRIM.
         * It and the immediate-mode triangle follow PRIM 4's last fan piece with no PRIM
         * command between: only the end of that piece's raster call keeps them from being
         * taken for it. */
        at = s_motion_vc;
        for (int row = 0; row < 4; row++)
            for (int col = 0; col < 4; col++)
                motion_vtx(0xff40ff40u, 0.625f + 0.0625f * (float)col, 0.875f - 0.0625f * (float)row, 0.0f);
        W(0x01, at & 0x00FFFFFFu);
        W(0x36, (1u << 8) | 1u);           /* PATCHDIVISION 1x1 */
        W(0x37, patch_prim);               /* PATCHPRIMITIVE triangles, lines or points */
        W(0x05, 0x0404u);                  /* BEZIER 4x4 */
        if (patch_prim) W(0x37, 0u);       /* back to triangles for whatever runs next */
    }
    if (flags & (MS_UNNAMED | MS_IMMEDIATE)) {
        /* An immediate-mode triangle: vertices latched by commands, no PRIM. */
        W(0x12, through);
        W(0xF6, 0x00FFFFFFu);
        W(0xF8, 255u);
        immediate_vertex(3u, 20, 150);
        immediate_vertex(7u, 60, 150);
        immediate_vertex(7u, 20, 180);
    }
    if (flags & (MS_IMM_LINE | MS_IMM_POINT)) {
        /* An immediate-mode line or point, flushed by a NOP. */
        W(0x12, through);
        W(0xF6, 0x00FFFFFFu);
        W(0xF8, 255u);
        if (flags & MS_IMM_LINE) {
            immediate_vertex(1u, 20, 150);
            immediate_vertex(7u, 60, 170);
        } else {
            immediate_vertex(0u, 30, 160);
        }
        W(0x00, 0u);
    }
    if (flags & MS_UNNAMED) {
        /* PRIM 5, a line, and PRIM 6, a point. */
        at = s_motion_vc;
        motion_vtx(0xffffffffu, 0.0f, 0.875f, 0.0f);
        motion_vtx(0xffffffffu, 0.5f, 0.875f, 0.0f);
        motion_vtx(0xffffffffu, -0.875f, 0.875f, 0.0f);
        W(0x12, plain);
        W(0x01, at & 0x00FFFFFFu);
        W(0x04, (1u << 16) | 2u);
        W(0x04, (0u << 16) | 1u);
    }
    W(0x0F, 0u);
    W(0x0C, 0u);
}

/* Everything one run of the list left behind. */
typedef struct {
    uint8_t vram[MOTION_VRAM_SIZE];
    uint16_t depth[272 * 512];
    GeState state;
    GeCpuProfileStats profile;
    uint32_t prims;
    unsigned long pixels, list[6];
    double clk;
} MotionRun;

static void motion_run(int flags, int frame, MotionRun *r) {
    memset(r, 0, sizeof *r);
    memset(SR_HOST(MOTION_VRAM), 0, MOTION_VRAM_SIZE);
    build_motion_list(flags, frame);
    configure("1", "1", "1", "1");         /* both profiles, every sample: all counters, from zero */
    const uint32_t prims = g_frame_prims;
    const unsigned long pixels = g_ge_pixels;
    expect(ge_run_list(LIST_MOTION, 0) == 0, "motion_tap", "list did not reach END");
    r->prims = g_frame_prims - prims;
    r->pixels = g_ge_pixels - pixels;
    r->list[0] = g_ge_list_through_cmds;
    r->list[1] = g_ge_list_transform_cmds;
    r->list[2] = g_ge_list_through_vertices;
    r->list[3] = g_ge_list_transform_vertices;
    r->list[4] = g_ge_list_through_sprites;
    r->list[5] = g_ge_list_transform_sprites;
    r->clk = ge_timing_run_clk();
    r->profile = snapshot();
    memcpy(&r->state, ge_state_ptr(), sizeof r->state);
    memcpy(r->vram, SR_HOST(MOTION_VRAM), MOTION_VRAM_SIZE);
    const uint16_t *depth = ge_zbuf_ptr();
    expect(depth != NULL, "motion_tap", "no depth surface");
    if (depth) memcpy(r->depth, depth, sizeof r->depth);
}

/* 1 when the two runs left the same of everything; says what differs otherwise. */
static int motion_same(const MotionRun *a, const MotionRun *b, const char *legs) {
    const struct { int same; const char *what; } part[] = {
        { memcmp(a->vram, b->vram, sizeof a->vram) == 0, "guest VRAM" },
        { memcmp(a->depth, b->depth, sizeof a->depth) == 0, "depth" },
        { memcmp(&a->state, &b->state, sizeof a->state) == 0, "GE state" },
        { same_profile(&a->profile, &b->profile), "profile counters" },
        { a->prims == b->prims && a->pixels == b->pixels && memcmp(a->list, b->list, sizeof a->list) == 0,
          "frame and list counters" },
        { a->clk == b->clk, "GE clock" },
    };
    int same = 1;
    for (size_t i = 0; i < sizeof part / sizeof part[0]; i++)
        if (!part[i].same) {
            char what[128];
            snprintf(what, sizeof what, "%s: %s differs", legs, part[i].what);
            expect(0, "motion_tap", what);
            same = 0;
        }
    return same;
}

static uint32_t motion_px(const MotionRun *r, unsigned x, unsigned y) {
    uint32_t px;
    memcpy(&px, r->vram + ((size_t)y * 512u + x) * 4u, 4u);
    return px;
}

/* The backend stand-in: it notes what it was handed and what the store called current, and
 * declines, so the software rasterizer draws the primitive. */
typedef struct {
    int n;                          /* vertices: 3 a triangle, 2 a sprite or a line, 1 a point */
    int line;
    int current;                    /* the store named a primitive for this call */
    MotionTapCurrent cur;
    GeVtx v[3];
} MotionSeen;

static MotionSeen s_motion_seen[64];
static unsigned s_motion_nseen;
static MotionTapFrame *s_motion_store;

static int motion_see(const GeVtx *a, const GeVtx *b, const GeVtx *c, int line) {
    if (s_motion_nseen < sizeof s_motion_seen / sizeof s_motion_seen[0]) {
        MotionSeen *s = &s_motion_seen[s_motion_nseen];
        memset(s, 0, sizeof *s);
        s->v[0] = *a;
        s->n = 1;
        if (b) s->v[s->n++] = *b;
        if (c) s->v[s->n++] = *c;
        s->line = line;
        s->current = motion_tap_current(s_motion_store, &s->cur);
    }
    s_motion_nseen++;
    return 0;
}
static int motion_hook_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)persp;
    return motion_see(a, b, c, 0);
}
static int motion_hook_sprite(const GeVtx *a, const GeVtx *b, int persp) {
    (void)persp;
    return motion_see(a, b, NULL, 0);
}
static int motion_hook_line(const GeVtx *a, const GeVtx *b, int persp) {
    (void)persp;
    return motion_see(a, b, NULL, 1);
}
static int motion_hook_point(const GeVtx *a, int persp) {
    (void)persp;
    return motion_see(a, NULL, NULL, 1);
}
/* Fill's wing copies: counted, with whether the store called a primitive current then. */
static unsigned s_motion_wing_calls, s_motion_wing_current;
static int motion_hook_wing_tri(uint32_t fb, int x0, int x1, const GeVtx *a, const GeVtx *b, const GeVtx *c,
                                int persp) {
    (void)fb; (void)x0; (void)x1; (void)a; (void)b; (void)c; (void)persp;
    s_motion_wing_calls++;
    if (motion_tap_current(s_motion_store, NULL)) s_motion_wing_current++;
    return 0;
}
static int motion_hook_wing_sprite(uint32_t fb, int x0, int x1, const GeVtx *p0, const GeVtx *p1, int persp) {
    (void)fb; (void)x0; (void)x1; (void)p0; (void)p1; (void)persp;
    s_motion_wing_calls++;
    if (motion_tap_current(s_motion_store, NULL)) s_motion_wing_current++;
    return 0;
}
static void motion_hook_flush(const char *reason) { (void)reason; }
static void motion_hook_vram_dirty(uint32_t addr, uint32_t bytes) { (void)addr; (void)bytes; }

static const float k_motion_viewport[6] = { 240.0f, -136.0f, -16001.0f, 2048.0f, 2048.0f, 32768.0f };

/* The store after frame `frame` of the list: the PRIMs, references, triangles and decisions. */
static void motion_expect_store(const MotionTapFrame *f, int flags, int frame) {
    static const struct { uint8_t type, through; uint32_t count, ntris, submitted; } want[7] = {
        { 6, 1, 2, 1, 1 }, { 4, 0, 6, 4, 4 }, { 3, 0, 6, 2, 2 }, { 6, 1, 2, 1, 1 }, { 3, 0, 3, 1, 2 },
        { 1, 0, 2, 0, 0 }, { 0, 0, 1, 0, 0 },
    };
    static const struct { uint8_t type, through; uint32_t count, ntris, submitted; } want_sprite3d = { 6, 0, 4, 2, 1 };
    const int sprite3d = (flags & MS_SPRITE3D) != 0;
    const uint32_t nprims = (flags & MS_UNNAMED) ? 7u : sprite3d ? 6u : 5u, ntris = sprite3d ? 11u : 9u;
    const GeState *ge = ge_state_ptr();
    MotionTapView v;
    motion_tap_frame_view(f, &v);
    expect(v.nprims == nprims && v.ntris == ntris &&
           v.nrefs == ((flags & MS_UNNAMED) ? 22u : sprite3d ? 23u : 19u) && (v.flags & ~MOTION_TAP_CLOSED) == 0u &&
           v.dropped == 0u && v.late == 0u, "motion_tap",
           "the store holds every PRIM, triangle and sprite of the list");
    if (v.nprims != nprims || v.ntris != ntris) return;
    for (uint32_t s = 0; s < nprims; s++) {
        const MotionTapPrim *p = &v.prims[s];
        const uint8_t wtype = sprite3d && s == 5u ? want_sprite3d.type : want[s].type;
        const uint8_t wthrough = sprite3d && s == 5u ? want_sprite3d.through : want[s].through;
        const uint32_t wcount = sprite3d && s == 5u ? want_sprite3d.count : want[s].count;
        const uint32_t wntris = sprite3d && s == 5u ? want_sprite3d.ntris : want[s].ntris;
        const uint32_t wsub = sprite3d && s == 5u ? want_sprite3d.submitted : want[s].submitted;
        expect(p->type == wtype && p->through == wthrough && p->count == wcount && p->ntris == wntris &&
               p->submitted == wsub, "motion_tap", "a PRIM's type, mode, vertex count, records and raster calls");
        expect(p->list_addr == LIST_MOTION && (s == 0 || p->cmd_addr > v.prims[s - 1].cmd_addr) &&
               p->cmd_addr > LIST_MOTION && p->fbp == ge->fbp && p->fbw == 512u && p->zbp == ge->zbp &&
               p->zbw == 512u && p->tex_addr == 0u && p->clut_addr == 0u, "motion_tap",
               "a PRIM's list, command address and target");
        /* The clear comes before the list sets the viewport and offset. */
        expect((p->flags & GE_MOTION_PRIM_DEPTH_CLIP) &&
               (s == 0 || (p->offset[0] == 1808.0f && p->offset[1] == 1912.0f &&
                           memcmp(p->viewport, k_motion_viewport, sizeof p->viewport) == 0)),
               "motion_tap", "a PRIM's projection state");
    }
    /* PRIM 0, the clear: a through-mode sprite in clear mode, its corners as stored. */
    const MotionTapPrim *p = &v.prims[0];
    const GeMotionVtx *r = &v.refs[p->first_ref];
    expect(p->state_class == GE_MOTION_CLASS_CLEAR && (p->flags & GE_MOTION_PRIM_FLAT) &&
           !(p->flags & (GE_MOTION_PRIM_CULL | GE_MOTION_PRIM_FOG | GE_MOTION_PRIM_INDEXED)) &&
           p->camera == MOTION_TAP_NO_CAMERA && p->index_state == MOTION_INDEX_NONE && p->ibase == 0u, "motion_tap",
           "the clear's state");
    expect(v.tris[p->first_tri].decision == GE_MOTION_DRAW && v.tris[p->first_tri].pos[0] == 0 &&
           v.tris[p->first_tri].pos[1] == 1 && v.tris[p->first_tri].pos[2] == 2 && r[1].clip[0] == 480.0f &&
           r[1].clip[1] == 272.0f && r[1].clip[3] == 1.0f && r[0].fog_arg == 1.0f && r[1].r == 0x10 &&
           r[1].g == 0x20 && r[1].b == 0x30 && r[1].a == 0xff, "motion_tap", "the clear's sprite record and corners");

    /* PRIM 1, the strip: every triangle drawn, positions in submission order (the cull swap on
     * every other triangle), and each reference the skinned position, fog argument and colour. */
    p = &v.prims[1];
    r = &v.refs[p->first_ref];
    expect(p->state_class == (GE_MOTION_CLASS_ZTEST | GE_MOTION_CLASS_ZWRITE) &&
           (p->flags & GE_MOTION_PRIM_CULL) && (p->flags & GE_MOTION_PRIM_FOG) && !(p->flags & GE_MOTION_PRIM_FLAT) &&
           p->camera == 0u && p->vtype == ((7u << 2) | (3u << 7) | (3u << 9) | (1u << 14)) &&
           p->vbase == MOTION_VERTS + 32u, "motion_tap", "the strip's state");
    for (int i = 2; i < 6; i++) {
        const MotionTapTri *t = &v.tris[p->first_tri + (uint32_t)(i - 2)];
        const int swap = ((MOTION_CULL & 1u) == 0u) ^ (i & 1);
        expect(t->decision == GE_MOTION_DRAW && t->pieces == 0u && t->pos[0] == (swap ? i - 1 : i - 2) &&
               t->pos[1] == (swap ? i - 2 : i - 1) && t->pos[2] == i, "motion_tap",
               "a strip triangle's decision and submission order");
    }
    float bone1[3];
    motion_bone1(frame, bone1);
    for (int i = 0; i < 6; i++) {
        float pos[3], w1, clip[3];
        uint32_t color;
        motion_strip_vertex(i, pos, &w1, &color);
        for (int a = 0; a < 3; a++) clip[a] = pos[a] * (1.0f - w1) + (pos[a] + bone1[a]) * w1;
        expect(v.ref_set[p->first_ref + (uint32_t)i] && r[i].clip[0] == clip[0] && r[i].clip[1] == clip[1] &&
               r[i].clip[2] == clip[2] && r[i].clip[3] == 1.0f, "motion_tap", "a strip reference's clip position");
        expect(r[i].fog_arg == clip[2] + 0.25f && r[i].r == (int)(color & 0xffu) &&
               r[i].g == (int)((color >> 8) & 0xffu) && r[i].b == 0x80 && r[i].a == 0xff, "motion_tap",
               "a strip reference's unclamped fog argument and colour");
    }
    expect(r[0].fog_arg < 0.0f && r[5].fog_arg > 0.0f && r[5].fog_arg < 1.0f, "motion_tap",
           "the strip has a fog argument below the clamp and one inside it");

    /* PRIM 2, the quad: indexed, so position i is the vertex its index names. */
    p = &v.prims[2];
    r = &v.refs[p->first_ref];
    expect((p->flags & GE_MOTION_PRIM_INDEXED) && (p->flags & GE_MOTION_PRIM_FLAT) && !(p->flags & GE_MOTION_PRIM_CULL) &&
           p->index_state == MOTION_INDEX_HASHED && p->index_size == 6u && p->ibase == MOTION_INDICES &&
           p->vtype == ((7u << 2) | (3u << 7) | VT_INDEX8), "motion_tap", "the quad's state and index bytes");
    for (int i = 0; i < 6; i++) {
        const float *q = k_motion_quad[k_motion_quad_index[i]];
        expect(r[i].clip[0] == q[0] + motion_quad_tx(frame) && r[i].clip[1] == q[1] && r[i].clip[2] == q[2] &&
               r[i].clip[3] == 1.0f && r[i].fog_arg == 1.0f &&
               r[i].r == (int)(k_motion_quad_color[k_motion_quad_index[i]] & 0xffu), "motion_tap",
               "a quad reference is the vertex its index names, moved by the world matrix");
    }
    expect(v.tris[p->first_tri].decision == GE_MOTION_DRAW && v.tris[p->first_tri + 1u].decision == GE_MOTION_DRAW &&
           v.tris[p->first_tri + 1u].pos[0] == 3 && v.tris[p->first_tri + 1u].pos[2] == 5, "motion_tap",
           "the quad's two triangles");

    /* PRIM 3, the sprite. */
    p = &v.prims[3];
    r = &v.refs[p->first_ref];
    expect(v.tris[p->first_tri].decision == GE_MOTION_DRAW && r[0].clip[0] == 300.25f + motion_sprite_dx(frame) &&
           r[0].clip[1] == 20.5f && r[0].clip[2] == 9000.0f && r[1].clip[0] == 340.75f + motion_sprite_dx(frame) &&
           r[1].clip[1] == 60.25f && r[1].clip[2] == 1000.0f && r[1].clip[3] == 1.0f && r[1].r == 0xe0, "motion_tap",
           "the sprite's corners");

    /* PRIM 4, across the near plane: one record, clipped, both fan pieces handed over. */
    p = &v.prims[4];
    r = &v.refs[p->first_ref];
    expect(v.tris[p->first_tri].decision == GE_MOTION_CLIP && v.tris[p->first_tri].pieces == 3u &&
           r[2].clip[2] == -3.0f && r[2].clip[3] == 1.0f && r[0].clip[0] == -0.5f, "motion_tap",
           "the near-clipped triangle's decision, fan pieces and source vertices");

    /* PRIMs 5 and 6, the line and the point: PRIMs with no record and nothing handed over under
     * their name. The patch and the immediate-mode triangle are not PRIMs and leave nothing. */
    if (flags & MS_UNNAMED)
        expect(v.prims[5].ntris == 0u && !v.ref_set[v.prims[5].first_ref] && !v.ref_set[v.prims[5].first_ref + 1u] &&
               v.prims[6].ntris == 0u && !v.ref_set[v.prims[6].first_ref], "motion_tap",
               "the line and point PRIMs hold no record");
    /* PRIM 5, the transform-mode sprites: one record each, the first dropped on its first corner
     * (one corner computed), the second drawn with both corners in order. */
    if (sprite3d) {
        const float dx = motion_sprite3d_dx(frame);
        p = &v.prims[5];
        r = &v.refs[p->first_ref];
        const MotionTapTri *t0 = &v.tris[p->first_tri], *t1 = &v.tris[p->first_tri + 1u];
        expect(p->camera == 0u && t0->decision == GE_MOTION_DROP && t0->pos[0] == 0 && t0->pos[1] == 1 &&
               t0->pos[2] == 1 && t1->decision == GE_MOTION_DRAW && t1->pos[0] == 2 && t1->pos[1] == 3 &&
               t1->pos[2] == 2 && v.ref_set[p->first_ref] && !v.ref_set[p->first_ref + 1u] && r[0].clip[0] == 10.0f &&
               r[2].clip[0] == -1.05f + dx && r[2].clip[2] == 0.25f && r[2].r == 0x20 && r[3].clip[0] == -0.75f + dx &&
               r[3].clip[2] == -0.25f && r[3].r == 0xc0 && r[3].clip[3] == 1.0f, "motion_tap",
               "the transform-mode sprites: the first dropped on its first corner, the second's corners as computed");
    }
    expect(v.ncameras == 1u && v.cameras[0].verts == ((flags & MS_UNNAMED) ? 18u : sprite3d ? 19u : 15u) &&
           v.cameras[0].view[0] == 1.0f && v.cameras[0].proj[15] == 1.0f && v.cameras[0].proj[11] == 0.0f,
           "motion_tap", "one camera, used by every transform-mode vertex");
    expect(!motion_tap_current(f, NULL), "motion_tap", "nothing is current once the list has ended");
}

static void test_ge_motion_tap(void) {
    MotionRun *off = (MotionRun *)malloc(sizeof *off), *on = (MotionRun *)malloc(sizeof *on);
    MotionRun *again = (MotionRun *)malloc(sizeof *again);
    MotionTapFrame *f = motion_tap_frame_create(0), *fa = motion_tap_frame_create(0);
    MotionTapFrame *fb = motion_tap_frame_create(0);
    MotionBuild *build = motion_build_create();
    if (!off || !on || !again || !f || !fa || !fb || !build) {
        expect(0, "motion_tap", "no memory");
        goto done;
    }

    /* No listener, a listener, no listener again: nothing ge.c produces may differ. */
    for (int timing = 0; timing < 2; timing++) {
        MotionTapView before, after;
        ge_timing_set_enabled(timing);
        motion_tap_frame_reset(f);
        /* One run first, so every leg starts from what a run of this list leaves: GE state the
         * list does not set, the depth mirror, the immediate-mode stream. */
        motion_run(MS_UNNAMED, 0, off);
        motion_run(MS_UNNAMED, 0, off);
        ge_motion_tap_set(motion_tap_frame_listener(f));
        motion_run(MS_UNNAMED, 0, on);
        ge_motion_tap_set(NULL);
        motion_tap_frame_view(f, &before);
        motion_run(MS_UNNAMED, 0, again);
        motion_tap_frame_view(f, &after);
        const int same_on = motion_same(off, on, timing ? "no listener against a listener, timing model on"
                                                        : "no listener against a listener");
        const int same_again = motion_same(off, again, timing ? "no listener against a removed one, timing model on"
                                                              : "no listener against a removed one");
        expect(same_on && same_again, "motion_tap",
               "a listener changes none of ge.c's results: VRAM, depth, GE state, counters and clock");
        expect(before.nprims == 7u && after.nprims == before.nprims && after.ntris == before.ntris &&
               after.nrefs == before.nrefs && after.late == 0u && after.dropped == 0u, "motion_tap",
               "a removed listener is not called");
        expect(off->prims >= 7u && off->pixels > 0ul && (!timing || off->clk > 0.0) && off->list[0] >= 2ul &&
               off->list[1] >= 5ul, "motion_tap", "the list drew its seven PRIMs");
        /* The scene is really there: each shape left pixels, so a draw the tap suppressed or
         * a clip that drew nothing could not pass as identical. */
        expect(motion_px(off, 10u, 260u) == MOTION_BG && motion_px(off, 120u, 80u) != MOTION_BG &&
               motion_px(off, 350u, 190u) != MOTION_BG && motion_px(off, 320u, 40u) == 0xff10b0e0u &&
               motion_px(off, 145u, 195u) != MOTION_BG &&
               (motion_px(off, 300u, 17u) == 0xffffffffu || motion_px(off, 300u, 16u) == 0xffffffffu) &&
               motion_px(off, 410u, 30u) != MOTION_BG, "motion_tap",
               "the strip, quad, sprite, clipped triangle, line and patch are in the frame");
        if (!timing) motion_expect_store(f, MS_UNNAMED, 0);
    }
    ge_timing_set_enabled(0);

    /* The stand-in backend: what is current during each hook call. */
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = motion_hook_tri;
    hooks.sprite = motion_hook_sprite;
    hooks.line = motion_hook_line;
    hooks.point = motion_hook_point;
    hooks.flush = motion_hook_flush;
    hooks.vram_dirty = motion_hook_vram_dirty;
    ge_set_gpu_hooks(&hooks);
    motion_tap_frame_reset(f);
    s_motion_store = f;
    s_motion_nseen = 0;
    ge_motion_tap_set(motion_tap_frame_listener(f));
    motion_run(MS_UNNAMED, 0, on);
    ge_motion_tap_set(NULL);
    expect(memcmp(on->vram, off->vram, sizeof on->vram) == 0 && memcmp(on->depth, off->depth, sizeof on->depth) == 0,
           "motion_tap", "a declining backend and a listener leave the software frame as it was");
    /* The PRIMs' own: 1 clear, 4 strip triangles, 2 quad triangles, 1 sprite, 2 fan pieces. Then
     * the unnamed ones: the patch's triangles, the immediate-mode triangle, the line, the point. */
    static const struct { int n, kind; uint32_t prim, tri; int piece; } named[10] = {
        { 2, MOTION_CUR_SPRITE, 0, 0, 0 }, { 3, MOTION_CUR_TRI, 1, 1, 0 }, { 3, MOTION_CUR_TRI, 1, 2, 0 },
        { 3, MOTION_CUR_TRI, 1, 3, 0 },    { 3, MOTION_CUR_TRI, 1, 4, 0 }, { 3, MOTION_CUR_TRI, 2, 5, 0 },
        { 3, MOTION_CUR_TRI, 2, 6, 0 },    { 2, MOTION_CUR_SPRITE, 3, 7, 0 }, { 3, MOTION_CUR_FAN, 4, 8, 0 },
        { 3, MOTION_CUR_FAN, 4, 8, 1 },
    };
    unsigned unnamed_lines = 0, unnamed_points = 0, unnamed_tris = 0;
    expect(s_motion_nseen >= 14u && s_motion_nseen <= 64u, "motion_tap", "the stand-in was offered every primitive");
    for (unsigned i = 0; i < s_motion_nseen && i < 64u; i++) {
        const MotionSeen *s = &s_motion_seen[i];
        if (i < 10u) {
            expect(s->n == named[i].n && !s->line && s->current && s->cur.kind == named[i].kind &&
                   s->cur.prim == named[i].prim && s->cur.tri == named[i].tri && s->cur.piece == named[i].piece,
                   "motion_tap", "during a hook call the store names the PRIM's primitive being drawn");
            continue;
        }
        expect(!s->current, "motion_tap",
               "a line, a point, a patch triangle or an immediate-mode triangle has no current primitive");
        if (s->line && s->n == 2) unnamed_lines++;
        else if (s->line) unnamed_points++;
        else if (s->n == 3) unnamed_tris++;
    }
    /* A 1x1 patch is two triangles; the immediate-mode triangle is the third. */
    expect(unnamed_lines == 1u && unnamed_points == 1u && unnamed_tris >= 3u, "motion_tap",
           "the line, the point, the patch and the immediate-mode triangle each reached the stand-in");
    MotionTapView vu;
    motion_tap_frame_view(f, &vu);
    expect(vu.unnamed == unnamed_tris + unnamed_lines + unnamed_points && vu.flags == 0u && vu.dropped == 0u,
           "motion_tap", "the store counts each raster call the tap named nothing for: the patch's and the "
           "immediate-mode triangles, the line and the point");
    motion_expect_store(f, MS_UNNAMED, 0);

    /* Two frames, matched, and frame B built at t = 1 against what ge.c handed over for it: the
     * list with the transform-mode sprites (MS_SPRITE3D), that list again with Fill on, once more
     * with the whole depth of the 32-bit depth buffer (g_ge_whole_depth), and the list as it is,
     * which the checks after the loop use. With Fill on the stand-in also takes the wing hooks, and
     * no primitive may be current during a wing copy. */
    MotionMatchFrame ma, mb;
    MotionMatchParams params;
    MotionMatchResult match;
    MotionTapView vb;
    int32_t pair[8];
    const MotionBuildResult *res = motion_build_result(build);
    unsigned checked = 0, fans = 0, parts = 0;
    static const struct { int flags, wing, whole; } runs[4] = {
        { MS_SPRITE3D, 0, 0 }, { MS_SPRITE3D, 64, 0 }, { MS_SPRITE3D, 0, 1 }, { 0, 0, 0 },
    };
    for (int run = 0; run < 4; run++) {
        const int rflags = runs[run].flags, sprite3d = (rflags & MS_SPRITE3D) != 0;
        const uint32_t nlisted = sprite3d ? 6u : 5u;
        hooks.wing_tri = runs[run].wing ? motion_hook_wing_tri : NULL;
        hooks.wing_sprite = runs[run].wing ? motion_hook_wing_sprite : NULL;
        s_motion_wing_calls = s_motion_wing_current = 0;
        if (runs[run].wing) {
            expect(ge_wide_set_wing(runs[run].wing) == runs[run].wing, "motion_tap", "Fill takes the wing width");
            ge_wide_note_display(MOTION_VRAM);
        }
        ge_set_gpu_hooks(&hooks);
        g_ge_whole_depth = runs[run].whole;
        motion_tap_frame_reset(fa);
        motion_tap_frame_reset(fb);
        s_motion_store = fa;
        ge_motion_tap_set(motion_tap_frame_listener(fa));
        motion_run(rflags, 0, on);
        motion_tap_frame_close(fa, NULL);
        s_motion_store = fb;
        s_motion_nseen = 0;
        ge_motion_tap_set(motion_tap_frame_listener(fb));
        motion_run(rflags, 1, on);
        ge_motion_tap_set(NULL);
        ge_set_gpu_hooks(NULL);
        g_ge_whole_depth = 0;
        if (runs[run].wing) {
            expect(s_motion_wing_calls > 0u && s_motion_wing_current == 0u, "motion_tap",
                   "Fill copied primitives into a wing, and no wing copy was taken for the primitive it copies");
            ge_wide_set_wing(0);
        }
        motion_tap_frame_close(fb, fa);
        motion_expect_store(fa, rflags, 0);
        motion_expect_store(fb, rflags, 1);

        motion_tap_match_frame(fa, &ma);
        motion_tap_match_frame(fb, &mb);
        motion_tap_frame_view(fb, &vb);
        motion_match_default_params(&params);
        expect(ma.nprims == nlisted && mb.nprims == nlisted, "motion_tap",
               "the matcher's list holds the PRIMs that drew");
        if (ma.nprims != nlisted || mb.nprims != nlisted) goto done;
        /* The quad at clip x 0.5..0.75, y -0.25..-0.5 in frame 1: screen x 360..420, y 170..204. */
        expect(mb.prims[2].bbox[0] == 360.0f && mb.prims[2].bbox[1] == 170.0f && mb.prims[2].bbox[2] == 420.0f &&
               mb.prims[2].bbox[3] == 204.0f && mb.prims[2].iaddr == MOTION_INDICES && mb.prims[2].flags == 0u &&
               mb.camera.valid, "motion_tap", "a PRIM's box is of the vertices ge.c handed to the rasterizer");
        expect(motion_match(&ma, &mb, &params, NULL, pair, NULL, &match) == 0 && match.flags == 0u &&
               pair[0] == 0 && pair[1] == 1 && pair[2] == 2 && pair[3] == 3 && pair[4] == 4 &&
               (!sprite3d || pair[5] == 5), "motion_tap", "the matcher pairs every PRIM that drew");
        const int planned = motion_build_plan(build, fa, fb, pair, &match);
        if (planned != 1) fprintf(stderr, "motion_tap: run %d: why %#x\n", run, (unsigned)res->why);
        expect(planned == 1 && res->why == 0u && res->paired == nlisted && res->unpaired == 0u, "motion_tap",
               "the frame between the two can be built");
        /* Built: 4 strip triangles, 2 quad triangles, the sprite, and the moving transform-mode
         * sprite. B's own: the clear and the triangle across the near plane, neither of which
         * moved. The dropped transform-mode sprite did not move either, so it is nothing. */
        expect(res->built == (sprite3d ? 8u : 7u) && res->copied == 2u, "motion_tap",
               "the moving primitives are built, two are B's own");
        checked = fans = parts = 0;
        for (unsigned i = 0; i < s_motion_nseen && i < 64u; i++) {
            const MotionSeen *s = &s_motion_seen[i];
            MotionBuiltVert sub[3], out[3];
            expect(s->current, "motion_tap", "every primitive of frame B has a source");
            if (!s->current) continue;
            for (int c = 0; c < s->n; c++) parts += s->v[c].z != floorf(s->v[c].z);
            const int kind = motion_build_prim(build, s->cur.tri, 1.0f, out, NULL);
            if (s->cur.kind == MOTION_CUR_FAN) {
                expect(kind == MOTION_ITEM_COPY_B, "motion_tap", "a still near-clipped triangle's pieces are B's own");
                fans++;
                continue;
            }
            if (s->cur.prim == 0u) {
                expect(kind == MOTION_ITEM_COPY_B, "motion_tap", "the clear is B's own");
                continue;
            }
            /* The backend's vertex rule (put_vert) on what ge.c handed over: motion_tap.c's own
             * statement of it, which motion_tap_selftest checks against its restatement of put_vert. */
            memset(sub, 0, sizeof sub);
            motion_backend_vertices((vb.prims[s->cur.prim].flags & GE_MOTION_PRIM_FLAT) != 0, s->v, s->n, sub);
            expect(kind == MOTION_ITEM_BUILT && motion_build_check(build, s->cur.tri, sub) == 1, "motion_tap",
                   "t = 1 gives the vertices ge.c handed over for frame B, bit for bit");
            for (int c = 0; kind == MOTION_ITEM_BUILT && c < s->n; c++)
                expect(memcmp(&out[c].x, &sub[c].x, 4) == 0 && memcmp(&out[c].y, &sub[c].y, 4) == 0 &&
                       memcmp(&out[c].z, &sub[c].z, 4) == 0 && memcmp(&out[c].rw, &sub[c].rw, 4) == 0 &&
                       memcmp(&out[c].fog, &sub[c].fog, 4) == 0 && out[c].rgba == sub[c].rgba &&
                       (s->n == 2 || (memcmp(&out[c].u, &sub[c].u, 4) == 0 && memcmp(&out[c].v, &sub[c].v, 4) == 0)),
                       "motion_tap", "a vertex built at t = 1 is not the one ge.c handed over");
            checked++;
        }
        expect(checked == (sprite3d ? 8u : 7u) && fans == 2u && res->t1_mismatch == 0u && res->why == 0u, "motion_tap",
               "every moving primitive was compared at t = 1");
        expect((parts != 0u) == runs[run].whole, "motion_tap", "only the whole depth has parts of a step in this list");
    }
    /* Halfway: the quad's first vertex at clip x 0.25 + 0.1875, screen x 345; the sprite's
     * corners at 301.5 and 342: pixels 301 to 341. */
    MotionBuiltVert out[3];
    expect(motion_build_prim(build, vb.prims[2].first_tri, 0.5f, out, NULL) == MOTION_ITEM_BUILT &&
           out[0].x == 345.0f && out[0].y == 170.0f && out[0].rw == 1.0f, "motion_tap",
           "the quad halfway between the frames");
    expect(motion_build_prim(build, vb.prims[3].first_tri, 0.5f, out, NULL) == MOTION_ITEM_BUILT &&
           out[0].x == 301.0f && out[0].y == 20.0f && out[1].x == 342.0f && out[1].y == 60.0f &&
           out[0].z == 1000.0f && out[0].rgba == 0xff10b0e0u, "motion_tap", "the sprite halfway between the frames");
    /* Frame B again, with the Bezier patch drawn as triangles, lines and points, then with an
     * immediate-mode triangle, line and point: ge.c draws them with no PRIM, so nothing places
     * them in the frame between, and the plan refuses it. The patch is one quad: two
     * triangles, three lines or four points. */
    static const struct { int flags; const char *what; uint32_t unnamed; } legs[6] = {
        { MS_PATCH, "a Bezier patch", 2u },
        { MS_IMMEDIATE, "an immediate-mode triangle", 1u },
        { MS_PATCH_LINES, "a Bezier patch drawn as lines", 3u },
        { MS_PATCH_POINTS, "a Bezier patch drawn as points", 4u },
        { MS_IMM_LINE, "an immediate-mode line", 1u },
        { MS_IMM_POINT, "an immediate-mode point", 1u },
    };
    for (int leg = 0; leg < 6; leg++) {
        const char *what = legs[leg].what;
        const uint32_t want = legs[leg].unnamed;
        MotionMatchFrame mu;
        MotionMatchResult mres;
        int32_t upair[8];
        motion_tap_frame_reset(f);
        ge_motion_tap_set(motion_tap_frame_listener(f));
        motion_run(legs[leg].flags, 1, on);
        ge_motion_tap_set(NULL);
        motion_tap_frame_close(f, fa);
        motion_tap_match_frame(f, &mu);
        MotionTapView vl;
        motion_tap_frame_view(f, &vl);
        if (vl.unnamed != want) fprintf(stderr, "motion_tap: %s: unnamed %u\n", what, (unsigned)vl.unnamed);
        expect(mu.nprims == 5u && vl.unnamed == want, "motion_tap",
               "the unnamed draw adds nothing to the matcher's list, and the store counts its raster calls");
        if (mu.nprims != 5u) continue;
        expect(motion_match(&ma, &mu, &params, NULL, upair, NULL, &mres) == 0 && mres.flags == 0u &&
               upair[0] == 0 && upair[4] == 4, "motion_tap", "the matcher pairs the five PRIMs");
        const int ok = motion_build_plan(build, fa, f, upair, &mres);
        if (ok != 0 || res->why != MOTION_WHY_UNKNOWN || res->unknown != want || res->built != 7u)
            fprintf(stderr, "motion_tap: %s: plan %d why %#x unknown %u built %u\n", what, ok, (unsigned)res->why,
                    (unsigned)res->unknown, (unsigned)res->built);
        expect(ok == 0 && res->why == MOTION_WHY_UNKNOWN && res->unknown == want && res->built == 7u,
               "motion_tap", "a frame B holding a patch or an immediate-mode primitive is refused as unknown");
    }
    printf("MOTION_TAP identical=3 legs x 2 timing models, built_at_t1=%u prims=%u refs=%u tris=%u bytes=%zu\n",
           checked, (unsigned)vb.nprims, (unsigned)vb.nrefs, (unsigned)vb.ntris, vb.bytes);

done:
    ge_motion_tap_set(NULL);
    ge_set_gpu_hooks(NULL);
    ge_timing_set_enabled(0);
    configure(NULL, NULL, NULL, NULL);
    motion_build_free(build);
    motion_tap_frame_free(f);
    motion_tap_frame_free(fa);
    motion_tap_frame_free(fb);
    free(off);
    free(on);
    free(again);
}

/* ---- --bench: disarmed flight recorder cost on the GE paths (#320) ---- */

#define LIST_BENCH       0x08120000u
#define BENCH_PRIMS      1024u
#define BENCH_RUNS_PER_ROUND 40u
#define BENCH_CALLS      20000000u
#define BENCH_FB_BYTES   (512u * 272u * 4u)

static uint64_t bench_now_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
#endif
}

static int bench_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t bench_fb_hash(void) {
    uint64_t h = 1469598103934665603u;
    const uint8_t *p = SR_HOST(0x04044000u);
    for (uint32_t i = 0; i < BENCH_FB_BYTES; i++) h = (h ^ p[i]) * 1099511628211u;
    return h;
}

/* One list of BENCH_PRIMS through-mode triangles after the common setup. */
static void bench_build_list(void) {
    s_pc = LIST_BENCH;
    emit_setup();
    uint32_t tri = vtx(10.0f, 40.0f, 0.0f);          /* zero area: no pixels, so the */
    vtx(10.0f, 40.0f, 0.0f);                         /* per-primitive bookkeeping dominates */
    vtx(10.0f, 40.0f, 0.0f);
    W(0x12, VT_THROUGH);
    for (uint32_t i = 0; i < BENCH_PRIMS; i++) prim(3, 3, tri);
    W(0x0F, 0);                                          /* FINISH */
    W(0x0C, 0);                                          /* END */
}

static void bench_workload(const char *name, uint32_t list, uint32_t prims, uint32_t rounds) {
    uint64_t *samples = (uint64_t *)malloc(rounds * sizeof *samples);
    if (!samples) exit(2);
    configure(NULL, NULL, NULL, NULL);                   /* every profile off */
    memset(SR_HOST(0x04044000u), 0, BENCH_FB_BYTES);
    for (uint32_t i = 0; i < 4u; i++) run_list(list, name);  /* warm up */
    for (uint32_t r = 0; r < rounds; r++) {
        uint64_t t0 = bench_now_ns();
        for (uint32_t i = 0; i < BENCH_RUNS_PER_ROUND; i++) run_list(list, name);
        samples[r] = (bench_now_ns() - t0) / BENCH_RUNS_PER_ROUND;
    }
    uint64_t hash = bench_fb_hash();
    qsort(samples, rounds, sizeof *samples, bench_cmp);
    printf("GE_FLIGHT_BENCH flavour=%s workload=%s prims=%" PRIu32 " rounds=%" PRIu32
           " ns_per_list_median=%" PRIu64 " ns_per_list_min=%" PRIu64 " fb_hash=%016" PRIx64 "\n",
#ifdef SR_FLIGHT_RECORDER_LINKED
           "linked",
#else
           "absent",
#endif
           name, prims, rounds, samples[rounds / 2u], samples[0], hash);
    free(samples);
}

/* #3407. Compare whole targets and counters against the original software paths.
 * PSP-GE-RASTER-001 covers pitch, masks, blending and dither. PSP-GE-EXACT-006
 * covers both truncations of the filter. The pictures here are synthetic. */
unsigned ge_test_2d_paths(int disable);

static void draw_2d(unsigned fmt, unsigned flags, unsigned cmd, unsigned data) {
    const int tri = flags & 1u, clear = fmt == 0, movie = fmt == 3;
    const float w = (flags & 1024u) ? 48 : movie && (flags & 2u) ? 32 : 64;
    const int unit = movie || (flags & 512u);
    const float l = unit ? 0 : -3.25f, t = unit ? 0 : -5.125f;
    const float r = unit ? w + !!(flags & 2048u) : 74.5f, b = unit ? 64 + !!(flags & 4096u) : 81.25f;
    const float v[] = { l,t,0,0,0, r,b,w,64,0, r,t,w,0,0 };
    memcpy(SR_HOST(SCIS_VERTS), v, sizeof v);
    s_pc = SCIS_LIST;
    W(0x10, 0x080000u); W(0x13, 0); W(0x15, 0); W(0x16, 0xFFFFFu);
    W(0x9C, SCIS_FB & 0xFFFFFFu); W(0x9D, 80); W(0xD2, 3);
    W(0xD4, (3u << 10) | 1u); W(0xD5, (62u << 10) | 62u);
    for (unsigned c = 0x17; c <= 0x28; c++) W(c, 0);
    W(0x20, (flags >> 6) & 1u); W(0x21, (flags >> 7) & 1u); W(0xDF, 0x32);
    for (unsigned i = 0; i < 4; i++) W(0xE2 + i, 0xF203u ^ (i * 0x1111u));
    W(0xE7, 1); W(0xE8, clear ? 0x500A51u : 0); W(0xE9, clear ? 0x5Au : 0);
    W(0x55, 0x217EFDu); W(0x58, 0xA2u); W(0xD3, clear ? 0x301u : 0);
    W(0x1E, !clear); W(0xC0, 0); W(0xC2, (flags & 256u) << 8 | (!movie && (flags & 2u))); W(0xC3, fmt);
    W(0xB0, CLUT_SRC & 0xFFFFFFu); W(0xB1, 0x080000u);
    W(0xC5, 0xFF00u | ((flags >> 2) & 3u)); W(0xC4, 32);
    W(0xA0, BLX_TEX & 0xFFFFFFu); W(0xA8, 0x080000u | (movie ? 64u : 80u)); W(0xB8, 0x606u);
    W(0xC6, ((flags >> 4) & 1u) | ((flags & 32u) << 3));
    W(0xC7, ((flags >> 2) & 1u) | ((flags & 8u) << 5)); W(0xC8, 1); W(0xC9, 0x103u);
    W(0x12, 0x800183u);
    W(0xD8, 1); W(0xDB, 1); W(0xDC, 1); W(0xDE, 1);
    W(cmd, data);
    prim(tri ? 3 : 6, tri ? 3 : 2, SCIS_VERTS);
    W(0xD3, 0); W(0x0C, 0);
}

static void check_2d(unsigned fmt, unsigned flags, unsigned cmd, unsigned data, unsigned want) {
    uint32_t ref[80 * 64], *fb = (uint32_t *)SR_HOST(SCIS_FB);
    draw_2d(fmt, flags, cmd, data);
    unsigned long samples = 0, lit = 0, pixels = 0, nonblack = 0;
    for (int leg = 0; leg < 2; leg++) {
        ge_test_2d_paths(!leg);
        for (unsigned k = 0; k < 80 * 64; k++) fb[k] = blx_hash(k + flags);
        unsigned long s = g_tex_samples, l = g_tex_nonzero, p = g_ge_pixels;
        run_list(SCIS_LIST, "2d");
        if (!leg) {
            memcpy(ref, fb, sizeof ref);
            samples = g_tex_samples - s; lit = g_tex_nonzero - l;
            pixels = g_ge_pixels - p; nonblack = g_list_nonblack;
        } else {
            unsigned paths = ge_test_2d_paths(0);
            char msg[128];
            snprintf(msg, sizeof msg, "format %u flags %u command %02x/%x paths %u want %u",
                     fmt, flags, cmd, data, paths, want);
            expect(pixels && !memcmp(ref, fb, sizeof ref) && g_tex_samples - s == samples &&
                   g_tex_nonzero - l == lit && g_ge_pixels - p == pixels && g_list_nonblack == nonblack,
                   "2d parity", msg);
            expect(paths == want, "2d selection", msg);
        }
    }
}

static void test_2d(uint32_t rounds) {
    enum { N = 80 * 64 };
    uint32_t *fb = (uint32_t *)SR_HOST(SCIS_FB);
    int twin = ge_twin_mode();
    ge_twin_set_mode(0);
    for (unsigned i = 0; i < 4096; i++) MEM_W32(BLX_TEX + 4u * i, blx_hash(i));
    for (unsigned i = 0; i < 256; i++) MEM_W32(CLUT_SRC + 4u * i, i ? blx_hash(i + 1) : 0);
    if (rounds) {
        static const unsigned fmt[] = { 4, 5, 0, 3, 4 }, flags[] = { 60, 191, 64, 48, 560 };
        for (unsigned i = 0; i < 5; i++) {
            draw_2d(fmt[i], flags[i], i == 4 ? 0xC5 : 0, i == 4 ? 0x1FF07 : 0);
            run_list(SCIS_LIST, "warmup");
            for (unsigned j = 0; j < rounds; j++) {
                memset(fb, 0x57, N * sizeof *fb);
                uint64_t start = bench_now_ns();
                for (unsigned k = 0; k < BENCH_RUNS_PER_ROUND; k++) run_list(SCIS_LIST, "2d");
                uint64_t ns = bench_now_ns() - start, hash = 0xCBF29CE484222325ull;
                for (unsigned k = 0; k < N; k++) hash = (hash ^ fb[k]) * 0x100000001B3ull;
                printf("GE_2D case=%u hash=%016" PRIx64 " ns=%" PRIu64 "\n", i, hash, ns);
            }
        }
    } else {
        /* Bits select triangle, swizzle, wrap U/V, min/mag, dither and blend. */
        for (unsigned fmt = 4; fmt <= 5; fmt++)
            for (unsigned flags = 0; flags < 256; flags++)
                check_2d(fmt, flags, 0, 0, flags & 64u ? 1 : 3);

        /* Change one command at a time. Path bits are palette, direct writes,
         * tiled clear, movie strip and the single bilinear tap, in that order. */
        static const struct { unsigned fmt, flags, cmd, data, paths; } cases[] = {
            {3, 48, 0, 0, 10}, {3, 50, 0, 0, 10},   /* 64 and 32 columns */
            {3, 1024, 0, 0, 2}, {3, 2048, 0, 0, 2}, {3, 4096, 0, 0, 2}, /* width, du, dv */
            {3, 48, 0x22, 1, 2}, {3, 48, 0x27, 1, 2}, {3, 48, 0xC9, 0, 2},
            {3, 48, 0x1E, 0, 2}, {3, 48, 0xC3, 2, 2},
            {4, 0, 0xD2, 1, 1}, {4, 0, 0x23, 1, 1}, {4, 0, 0x24, 1, 1},
            {4, 0, 0x28, 1, 1}, {4, 0, 0xE8, 1, 1}, {4, 0, 0xE9, 1, 1},
            {4, 128, 0xDF, 0, 1}, {4, 0, 0x15, 4, 1},
            {4, 0, 0x1E, 0, 2}, {4, 0, 0xD5, 0x3C0F, 2},
            {4, 0, 0xC2, 0x10000, 3}, {4, 0, 0xC6, 4, 3},
            {4, 256, 0xC6, 4, 2},             /* both mip conditions */
            {4, 560, 0, 0, 3}, {4, 48, 0xC5, 0x1FF07, 19},
            {4, 560, 0xC5, 0x1FF07, 19},       /* start and shift, all colours lit */
            {0, 0, 0, 0, 4}, {0, 64, 0, 0, 4}, {0, 64, 0xD3, 0x101, 4},
            {0, 64, 0xD2, 0, 4}, {0, 64, 0xD2, 1, 4}, {0, 64, 0xD2, 2, 4},
        };
        for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
            check_2d(cases[i].fmt, cases[i].flags, cases[i].cmd, cases[i].data, cases[i].paths);
        /* Only the final byte of the linear CLUT8 source belongs to a RAM target. */
        g_ge_ram_hi = BLX_TEX + 63 * 80 + 64;
        g_ge_ram_lo = g_ge_ram_hi - 1;
        check_2d(5, 0, 0, 0, 2);
        g_ge_ram_lo = g_ge_ram_hi = 0;
        s_clear_watch_addr = SCIS_FB;
        s_clear_watch_writes = 0;
        sr_set_last_writer_enabled(1);
        check_2d(4, 0, 0xD5, (10u << 10) | 62, 0);
        check_2d(0, 64, 0xD5, (10u << 10) | 62, 0);
        sr_set_last_writer_enabled(0);
        s_clear_watch_addr = 0;
        expect(s_clear_watch_writes == 4 * 8 * 62, "2d watch", "a store bypassed the watch");
        ge_twin_set_mode(1);
        check_2d(4, 0, 0, 0, 1);
        check_2d(0, 64, 0, 0, 0);
    }
    ge_twin_set_mode(twin);
}

static void bench_frontend(uint32_t rounds, unsigned stride);

static int bench_main(uint32_t rounds, const char *mode) {
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) return 2;
    g_mem = arena + 0x08000000u;
    if (!strcmp(mode, "--2d")) {
        test_2d(rounds);
        free(arena);
        return s_failures ? 1 : 0;
    }
    if (!strcmp(mode, "--frontend")) {
        bench_frontend(rounds, 16);
        bench_frontend(rounds, 256);
        bench_frontend(rounds, 272);
        free(arena);
        return s_failures ? 1 : 0;
    }
    build_lists();
    bench_build_list();
#ifdef SR_FLIGHT_RECORDER_LINKED
    /* The recorder is disarmed (SR_FLIGHT unset): the GE class reads as off, and the
     * cross-object class test, the call each list and present site makes, is timed alone. */
    if (sr_flight_class_enabled(SR_FLIGHT_CLASS_GE)) {
        fprintf(stderr, "ge_cpu_profile_validate_selftest: --bench needs SR_FLIGHT unset\n");
        return 2;
    }
    volatile uint32_t sink = 0;
    uint64_t t0 = bench_now_ns();
    for (uint32_t i = 0; i < BENCH_CALLS; i++) sink += (uint32_t)sr_flight_class_enabled(SR_FLIGHT_CLASS_GE);
    uint64_t dt = bench_now_ns() - t0;
    printf("GE_FLIGHT_BENCH flavour=linked class_check calls=%u ns_per_call_x1000=%" PRIu64
           " sink=%u\n", BENCH_CALLS, dt * 1000u / BENCH_CALLS, (unsigned)sink);
#endif
    bench_workload("scene", LIST_MAIN, 0, rounds);
    bench_workload("prims", LIST_BENCH, BENCH_PRIMS, rounds);
    free(arena);
    return s_failures ? 1 : 0;
}

/* ---- Per-draw transformed-vertex cache (SR_GE_VERTEX_CACHE_DISABLE) ----
 *
 * Indexed triangle lists with repeated u8 and u16 indices, fans (indexed and not) and an
 * indexed strip, through the real GE command path, with point and directional lights with
 * specular, texgen modes 1 and 2, fog, morph weights and skinning; then the same draw twice
 * with a different world matrix in between (the epoch case). Each case is its own list. The
 * whole run is made with the cache on and again with it off: the colour and depth buffers
 * must be identical. With the cache on every case must hit, every distinct vertex of a
 * draw must be transformed in that draw (a hit from an earlier draw, or from another address
 * in the same slot, breaks that), and hits plus misses must be the draw's vertex uses; with it
 * off nothing counts. One list's vertices are in VRAM, which a draw's own pixels may rewrite:
 * they must bypass the cache (no hit, no miss) and still render the same. The sparse profile must agree: its cache hits are the always-on hits,
 * its transformed vertices the misses (all uses with the cache off). */

#define VC_LIST       0x08500000u
#define VC_PLAIN      0x08510000u   /* VC_PLAIN_N plain vertices */
#define VC_SKIN       0x08520000u   /* VC_SKIN_N morphed, skinned vertices */
#define VC_INDICES    0x08530000u
#define VC_TEX        0x08540000u   /* 16x16 8888 */
#define VC_CLEAR_VERTS 0x08541000u
/* A copy of the plain grid in VRAM, past the colour target. Its first 4 KiB lie inside the
 * depth surface's 272-row guest span (VC_ZB to 0x041A1000), whose rows past 127 are loaded and
 * written back unchanged. */
#define VC_VRAM_VERTS 0x041A0000u
#define VC_FB         0x04180000u   /* 128x128 8888 */
#define VC_ZB         0x04190000u   /* 128x128 16-bit */
#define VC_CLEAR      0xFF203040u
#define VC_PLAIN_N    340u          /* 0-255 grid, 256-299 slot-collision set, 300-339 fan ring */
#define VC_SKIN_N     256u
/* float UV, 8888 colour, float normal, float position: 8 + 4 + 12 + 12 = 36 bytes. */
#define VT_VC_PLAIN   (3u | (7u << 2) | (3u << 5) | (3u << 7))
#define VC_PLAIN_STRIDE 36u
/* Two float weights, then the plain fields, two morph targets: 2 * (8 + 36) = 88 bytes. */
#define VT_VC_SKIN    (VT_VC_PLAIN | (3u << 9) | (1u << 14) | (1u << 18))
#define VC_SKIN_ONE   44u

static uint32_t s_vc_rng = 0x1234567u;
static float vc_rand(float lo, float hi) {
    s_vc_rng = s_vc_rng * 1664525u + 1013904223u;
    return lo + (hi - lo) * (float)(s_vc_rng >> 8) / 16777216.0f;
}

/* One vertex's plain fields at `p`: uv, colour, normal, position. */
static void vc_fields(uint8_t *p, float x, float y, float z) {
    float uv[2] = { vc_rand(0.0f, 1.0f), vc_rand(0.0f, 1.0f) };
    uint32_t color = 0xFF000000u | ((uint32_t)vc_rand(64.0f, 255.0f) << 16) |
                     ((uint32_t)vc_rand(64.0f, 255.0f) << 8) | (uint32_t)vc_rand(64.0f, 255.0f);
    float n[3] = { vc_rand(-0.6f, 0.6f), vc_rand(-0.6f, 0.6f), 1.0f };
    float pos[3] = { x, y, z };
    memcpy(p, uv, sizeof uv);
    memcpy(p + 8u, &color, 4);
    memcpy(p + 12u, n, sizeof n);
    memcpy(p + 24u, pos, sizeof pos);
}

/* A grid point of a 16x16 mesh across the view at depth -3 to -5. */
static void vc_grid(unsigned i, float *x, float *y, float *z) {
    *x = -1.6f + 0.2133f * (float)(i % 16u) + vc_rand(-0.03f, 0.03f);
    *y = -1.6f + 0.2133f * (float)(i / 16u) + vc_rand(-0.03f, 0.03f);
    *z = vc_rand(-5.0f, -3.0f);
}

static void vc_fill(void) {
    for (unsigned i = 0; i < VC_PLAIN_N; i++) {
        float x, y, z;
        if (i < 256u) vc_grid(i, &x, &y, &z);
        else if (i < 300u) { x = vc_rand(-1.5f, 1.5f); y = vc_rand(-1.5f, 1.5f); z = vc_rand(-4.5f, -2.5f); }
        else if (i == 300u) { x = 0.2f; y = -0.1f; z = -3.5f; }
        else {
            float a = 6.2831853f * (float)(i - 301u) / 39.0f;
            x = 0.2f + 1.3f * cosf(a); y = -0.1f + 1.3f * sinf(a); z = vc_rand(-4.0f, -3.0f);
        }
        vc_fields(SR_HOST(VC_PLAIN + i * VC_PLAIN_STRIDE), x, y, z);
    }
    for (unsigned i = 0; i < VC_SKIN_N; i++) {
        uint8_t *v = SR_HOST(VC_SKIN + i * 2u * VC_SKIN_ONE);
        for (unsigned t = 0; t < 2u; t++) {
            uint8_t *p = v + (size_t)t * VC_SKIN_ONE;
            float w[2] = { vc_rand(0.2f, 0.8f), vc_rand(0.2f, 0.8f) };
            float x, y, z;
            vc_grid(i, &x, &y, &z);
            memcpy(p, w, sizeof w);
            vc_fields(p + 8u, x, y, z);
        }
    }
    for (unsigned t = 0; t < 256u; t++) {
        uint32_t texel = 0xFF000000u | (t * 0x010305u);
        memcpy(SR_HOST(VC_TEX + t * 4u), &texel, 4);
    }
}

static void vc_matrix43(uint32_t select, uint32_t data, float angle, float tx, float ty) {
    float c = cosf(angle), s = sinf(angle);
    const float m[12] = { c, s, 0, -s, c, 0, 0, 0, 1, tx, ty, 0 };
    matrix(select, data, m, 12);
}

/* Every state a case relies on, written before each case's draw. */
static void vc_state(void) {
    static const float identity43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    static const float perspective[16] = {
        1, 0, 0, 0,  0, 1, 0, 0,  0, 0, -101.0f / 99.0f, -1,  0, 0, -200.0f / 99.0f, 0,
    };
    /* q = -z, above 0 for the vertices drawn: below it every pixel shows one texel (#5673). */
    static const float tgen[12] = { 0.31f, 0.05f, 0, -0.04f, 0.27f, 0, 0.11f, 0.09f, -1, 0.5f, 0.25f, 0 };
    static const float bones[24] = {
        1, 0, 0,  0, 1, 0,  0, 0, 1,  0, 0, 0,
        0.9f, 0.2f, 0,  -0.2f, 0.9f, 0,  0, 0, 1,  0.1f, -0.05f, 0.2f,
    };
    W(0x10, 0x080000);                               /* BASE */
    W(0x13, 0);
    W(0x9C, VC_FB & 0xFFFFFFu); W(0x9D, ((VC_FB >> 8) & 0xFF0000u) | 128u);
    W(0x9E, VC_ZB & 0xFFFFFFu); W(0x9F, ((VC_ZB >> 8) & 0xFF0000u) | 128u);
    W(0xD2, 3);                                      /* 8888 */
    W(0xD3, 0);                                      /* not clear mode */
    W(0xD4, 0); W(0xD5, (127u << 10) | 127u);
    W(0xD6, 0); W(0xD7, 0xFFFF);                     /* MINZ/MAXZ */
    W(0x1C, 1);                                      /* CLIPENABLE */
    W(0x1D, 0);                                      /* no culling */
    for (uint32_t c = 0x20; c <= 0x28; c++) W(c, 0); /* dither, blend, tests, AA, logic op off */
    W(0x23, 1); W(0xDE, 7); W(0xE7, 0);              /* depth test GEQUAL, depth writes on */
    W(0xE8, 0); W(0xE9, 0);                          /* write every channel */
    W(0x50, 1);                                      /* gouraud */
    W(0x42, f24(60.0f)); W(0x43, f24(-60.0f)); W(0x44, f24(10000.0f));
    W(0x45, f24(64.0f)); W(0x46, f24(64.0f)); W(0x47, f24(30000.0f));
    W(0x4C, 0); W(0x4D, 0);
    matrix(0x3A, 0x3B, identity43, 12);              /* WORLD */
    matrix(0x3C, 0x3D, identity43, 12);              /* VIEW */
    matrix(0x3E, 0x3F, perspective, 16);             /* PROJ */
    matrix(0x40, 0x41, tgen, 12);                    /* TGEN */
    matrix(0x2A, 0x2B, bones, 24);                   /* bones 0 and 1 */
    W(0x2C, f24(0.75f)); W(0x2D, f24(0.25f));        /* morph weights */
    /* Texture: 16x16 8888, nearest, repeat, modulate with alpha. */
    W(0xA0, VC_TEX & 0xFFFFFFu); W(0xA8, ((VC_TEX >> 8) & 0xFF0000u) | 16u);
    W(0xB8, (4u << 8) | 4u);
    W(0xC2, 0); W(0xC3, 3); W(0xC6, 0); W(0xC7, 0); W(0xC8, 0); W(0xC9, 0x100);
    W(0xCB, 0);                                      /* TEXFLUSH */
    W(0x48, f24(1.0f)); W(0x49, f24(1.0f)); W(0x4A, f24(0.0f)); W(0x4B, f24(0.0f));
    W(0x1E, 1);
    W(0xC0, 0); W(0xC1, 0 | (1u << 8));              /* UV mapping; env-map lights 0 and 1 */
    /* Lighting: a point light and a directional light, both diffuse + specular. */
    W(0x17, 1); W(0x18, 1); W(0x19, 1); W(0x1A, 0); W(0x1B, 0);
    W(0x5F, (1u << 8) | 1u); W(0x60, (0u << 8) | 1u);
    W(0x63, f24(0.5f)); W(0x64, f24(0.8f)); W(0x65, f24(-1.0f));
    W(0x66, f24(-0.4f)); W(0x67, f24(0.3f)); W(0x68, f24(1.0f));
    W(0x6F, f24(0.0f)); W(0x70, f24(0.0f)); W(0x71, f24(-1.0f));
    W(0x72, f24(0.0f)); W(0x73, f24(0.0f)); W(0x74, f24(-1.0f));
    W(0x7B, f24(1.0f)); W(0x7C, f24(0.15f)); W(0x7D, f24(0.02f));
    W(0x7E, f24(1.0f)); W(0x7F, f24(0.0f)); W(0x80, f24(0.0f));
    W(0x8F, 0x202020); W(0x90, 0xC0A080); W(0x91, 0xFFFFFF);
    W(0x92, 0x101010); W(0x93, 0x4060A0); W(0x94, 0xA0FFA0);
    W(0x53, 2);                                      /* diffuse from the vertex colour */
    W(0x54, 0x080808); W(0x55, 0x404040); W(0x56, 0xFFFFFF); W(0x57, 0xE0E0E0);
    W(0x58, 0xFF); W(0x5B, f24(12.0f)); W(0x5C, 0x303030); W(0x5D, 0xFF);
    W(0x5E, 1);                                      /* separate specular */
    W(0x1F, 1); W(0xCD, f24(7.0f)); W(0xCE, f24(0.2f)); W(0xCF, 0x6080A0);  /* fog */
}

typedef struct {
    const char *name;
    uint32_t vtype, vaddr, type, count;
    const void *indices;      /* NULL: not indexed */
    uint32_t tex_map_mode;
    float world_angle;
    int vram;                 /* 1: the vertices are in VRAM, every use bypasses the cache;
                               * 2: the draw never repeats an address and skips the cache */
    unsigned long hits, misses, bypasses;   /* this run's counts */
} VcCase;

static uint8_t s_vc_u8_list[96], s_vc_u8_strip[38];
static uint16_t s_vc_u16_list[96 + 36], s_vc_u16_fan[16], s_vc_u16_skin[96];

/* Two triangles per grid quad (r, c) for rows r0.. and columns 0..cols-1 (indices r*16+c). */
static unsigned vc_quads(unsigned r0, unsigned rows, unsigned c0, unsigned cols, uint16_t *out) {
    unsigned n = 0;
    for (unsigned r = r0; r < r0 + rows; r++)
        for (unsigned c = c0; c < c0 + cols; c++) {
            uint16_t a = (uint16_t)(r * 16u + c), b = (uint16_t)(a + 1u);
            uint16_t d = (uint16_t)(a + 16u), e = (uint16_t)(a + 17u);
            out[n++] = a; out[n++] = b; out[n++] = d;
            out[n++] = b; out[n++] = e; out[n++] = d;
        }
    return n;
}

static void vc_build_indices(void) {
    uint16_t q[96];
    unsigned n = vc_quads(1, 4, 2, 4, q);                  /* 32 triangles, 25 vertices */
    for (unsigned i = 0; i < n; i++) s_vc_u8_list[i] = (uint8_t)q[i];
    /* u16: grid quads over vertices 0-31, then triangles over 256-282, which share slots
     * with the grid. A cache that ignored the address would hand back grid vertices. */
    n = vc_quads(0, 1, 0, 15, s_vc_u16_list);              /* 90 indices */
    for (unsigned j = 0; j < 12u; j++) {
        s_vc_u16_list[n++] = (uint16_t)(256u + j);
        s_vc_u16_list[n++] = (uint16_t)(257u + j);
        s_vc_u16_list[n++] = (uint16_t)(270u + j);
    }
    s_vc_u16_list[90 + 36 - 1] = 3;                        /* the last triangle reuses a grid vertex */
    s_vc_u16_list[90 + 36 - 2] = 2;
    /* Indexed fan: ring vertices around 300, the first ring vertex again to close it. */
    s_vc_u16_fan[0] = 300;
    for (unsigned j = 1; j < 15u; j++) s_vc_u16_fan[j] = (uint16_t)(300u + 2u * j);
    s_vc_u16_fan[15] = 302;
    vc_quads(6, 2, 3, 8, s_vc_u16_skin);                   /* 96 indices */
    /* u8 strip zig-zag over rows 9 and 10, a degenerate stitch, back over row 10 and 11. */
    unsigned k = 0;
    for (unsigned c = 2; c < 11u; c++) {
        s_vc_u8_strip[k++] = (uint8_t)(9u * 16u + c);
        s_vc_u8_strip[k++] = (uint8_t)(10u * 16u + c);
    }
    s_vc_u8_strip[k] = s_vc_u8_strip[k - 1]; k++;
    s_vc_u8_strip[k++] = (uint8_t)(10u * 16u + 2u);
    for (unsigned c = 2; c < 11u && k + 2u <= sizeof s_vc_u8_strip; c++) {
        s_vc_u8_strip[k++] = (uint8_t)(10u * 16u + c);
        s_vc_u8_strip[k++] = (uint8_t)(11u * 16u + c);
    }
}

static uint32_t vc_index(const VcCase *c, unsigned i) {
    if (!c->indices) return i;
    if (c->vtype & VT_INDEX16) return ((const uint16_t *)c->indices)[i];
    return ((const uint8_t *)c->indices)[i];
}

static unsigned vc_distinct(const VcCase *c) {
    static uint8_t seen[1024];
    unsigned n = 0;
    memset(seen, 0, sizeof seen);
    for (unsigned i = 0; i < c->count; i++) {
        uint32_t v = vc_index(c, i);
        if (!seen[v]) { seen[v] = 1; n++; }
    }
    return n;
}

/* Triangle vertex uses draw_prim_xform_triangles makes for the case. */
static unsigned vc_uses(const VcCase *c, int strip_cache) {
    if (c->count < 3u) return 0;
    if (c->type == 3u) return c->count / 3u * 3u;
    if (c->type == 4u && strip_cache) return c->count;
    return (c->count - 2u) * 3u;
}

/* Written into the case's list after its state and texture map mode (test_ge_vertex_cache_changes):
 * the one thing that differs between the two draws of a change pair. */
static void (*s_vc_change)(void);

static void vc_run_case(VcCase *c) {
    uint32_t index_addr = VC_INDICES;
    if (c->indices) {
        size_t bytes = (size_t)c->count * ((c->vtype & VT_INDEX16) ? 2u : 1u);
        if (bytes > VC_TEX - VC_INDICES) {   /* the index area ends where the texture starts */
            expect(0, c->name, "the case's indices overrun the index area");
            return;
        }
        memcpy(SR_HOST(index_addr), c->indices, bytes);
    }
    s_pc = VC_LIST;
    vc_state();
    vc_matrix43(0x3A, 0x3B, c->world_angle, 0.05f * c->world_angle, -0.03f * c->world_angle);
    W(0xC0, c->tex_map_mode);
    if (s_vc_change) s_vc_change();
    W(0x12, c->vtype);
    if (c->indices) W(0x02, index_addr);
    W(0x10, (c->vaddr >> 8) & 0xFF0000u);           /* BASE for VADDR (0x04 for VRAM vertices) */
    prim(c->type, c->count, c->vaddr);
    W(0x0C, 0);
    unsigned long hits = g_ge_vertex_cache_hits, misses = g_ge_vertex_cache_misses;
    unsigned long bypasses = g_ge_vertex_cache_bypasses;
    expect(ge_run_list(VC_LIST, 0) == 0, c->name, "list did not reach END");
    c->hits = g_ge_vertex_cache_hits - hits;
    c->misses = g_ge_vertex_cache_misses - misses;
    c->bypasses = g_ge_vertex_cache_bypasses - bypasses;
}

/* Clear the case's colour and depth through the GE: a clear-mode sprite, so the depth the
 * GE keeps for the target starts at 0 in each run. */
static void vc_clear(void) {
    uint32_t v = depth_test_vertex(VC_CLEAR_VERTS, 0u, 0u, 0u, VC_CLEAR);
    (void)depth_test_vertex(v, 128u, 128u, 0u, VC_CLEAR);
    s_pc = VC_LIST;
    vc_state();
    W(0x1E, 0); W(0x1F, 0); W(0x17, 0);
    W(0x12, (7u << 2) | (2u << 7) | (1u << 23));    /* 8888 colour, 16-bit position, through */
    W(0xD3, 1u | 0x100u | 0x200u | 0x400u);          /* clear colour, alpha, depth */
    prim(6u, 2u, VC_CLEAR_VERTS);
    W(0xD3, 0u);
    W(0x0C, 0u);
    expect(ge_run_list(VC_LIST, 0) == 0, "vertex_cache", "clear list did not reach END");
}

static void test_ge_vertex_cache(int strip_cache) {
    VcCase cases[] = {
        { "vertex_cache[u8-list]", VT_VC_PLAIN | VT_INDEX8, VC_PLAIN, 3, 96, s_vc_u8_list, 0, 0.0f, 0, 0, 0, 0 },
        { "vertex_cache[u16-list-texgen1]", VT_VC_PLAIN | VT_INDEX16, VC_PLAIN, 3, 126, s_vc_u16_list,
          1u | (0u << 8), 0.0f, 0, 0, 0, 0 },
        { "vertex_cache[fan-texgen2]", VT_VC_PLAIN, VC_PLAIN + 300u * VC_PLAIN_STRIDE, 5, 14, NULL, 2u,
          0.0f, 0, 0, 0, 0 },
        { "vertex_cache[u16-fan]", VT_VC_PLAIN | VT_INDEX16, VC_PLAIN, 5, 16, s_vc_u16_fan, 0, 0.3f, 0, 0, 0, 0 },
        { "vertex_cache[skin-morph-u16-list-texgen1n]", VT_VC_SKIN | VT_INDEX16, VC_SKIN, 3, 96,
          s_vc_u16_skin, 1u | (2u << 8), 0.0f, 0, 0, 0, 0 },
        { "vertex_cache[skin-morph-u8-strip]", VT_VC_SKIN | VT_INDEX8, VC_SKIN, 4, 38, s_vc_u8_strip, 0,
          -0.2f, 0, 0, 0, 0 },
        { "vertex_cache[epoch-first]", VT_VC_PLAIN | VT_INDEX8, VC_PLAIN, 3, 96, s_vc_u8_list, 0, 0.5f, 0, 0, 0, 0 },
        { "vertex_cache[epoch-second]", VT_VC_PLAIN | VT_INDEX8, VC_PLAIN, 3, 96, s_vc_u8_list, 0, -0.6f, 0, 0, 0, 0 },
        { "vertex_cache[vram-u8-list]", VT_VC_PLAIN | VT_INDEX8, VC_VRAM_VERTS, 3, 96, s_vc_u8_list, 0,
          0.2f, 1, 0, 0, 0 },
        { "vertex_cache[plain-list]", VT_VC_PLAIN, VC_PLAIN + 32u * VC_PLAIN_STRIDE, 3, 48, NULL, 0,
          0.1f, 2, 0, 0, 0 },
        { "vertex_cache[plain-strip]", VT_VC_PLAIN, VC_PLAIN + 96u * VC_PLAIN_STRIDE, 4, 32, NULL, 0,
          -0.1f, 0, 0, 0, 0 },
    };
    enum { N = sizeof cases / sizeof cases[0] };
    /* A non-indexed strip repeats addresses only without the strip cache's rolling pair. */
    cases[N - 1].vram = strip_cache ? 2 : 0;
    /* Colour from guest VRAM (the linear view maps one to one), depth from the GE's own depth
     * buffer for the target (ge_zbuf_ptr), 128x128 each. */
    enum { PIXELS = 128 * 128 };
    uint32_t *fb[2] = { (uint32_t *)malloc((size_t)PIXELS * 4u), (uint32_t *)malloc((size_t)PIXELS * 4u) };
    uint16_t *zb[2] = { (uint16_t *)malloc((size_t)PIXELS * 2u), (uint16_t *)malloc((size_t)PIXELS * 2u) };
    GeCpuProfileStats profile[2];
    unsigned long total_hits[2] = { 0, 0 }, total_misses[2] = { 0, 0 };
    unsigned total_uses = 0;
    if (!fb[0] || !fb[1] || !zb[0] || !zb[1]) {
        expect(0, "vertex_cache", "no memory for the snapshots");
        free(fb[0]); free(fb[1]); free(zb[0]); free(zb[1]);
        return;
    }
    vc_fill();
    vc_build_indices();
    memcpy(SR_HOST(VC_VRAM_VERTS), SR_HOST(VC_PLAIN), (size_t)256u * VC_PLAIN_STRIDE);
    for (unsigned i = 0; i < N; i++) total_uses += vc_uses(&cases[i], strip_cache);

    for (int run = 0; run < 2; run++) {
        int cache_on = run == 0;
        env_set("SR_GE_VERTEX_CACHE_DISABLE", cache_on ? NULL : "1");
        ge_vertex_cache_reload_env();
        vc_clear();
        configure("1", "1", "1", NULL);
        for (unsigned i = 0; i < N; i++) {
            VcCase *c = &cases[i];
            vc_run_case(c);
            total_hits[run] += c->hits;
            total_misses[run] += c->misses + c->bypasses;
            if (c->vram == 2) {
                /* Every use is transformed outside the cache and counts nothing. */
                total_misses[run] += vc_uses(c, strip_cache);
                expect(c->hits == 0 && c->misses == 0 && c->bypasses == 0, c->name,
                       "a draw that never repeats an address went through the cache");
            } else if (cache_on && c->vram) {
                /* The draw's own pixels may rewrite VRAM, so no VRAM vertex is ever cached. */
                char what[160];
                snprintf(what, sizeof what, "a VRAM vertex went through the cache (hits=%lu misses=%lu "
                         "bypasses=%lu uses=%u)", c->hits, c->misses, c->bypasses,
                         vc_uses(c, strip_cache));
                expect(c->hits == 0 && c->misses == 0 && c->bypasses == vc_uses(c, strip_cache),
                       c->name, what);
            } else if (cache_on) {
                char what[160];
                unsigned distinct = vc_distinct(c), uses = vc_uses(c, strip_cache);
                snprintf(what, sizeof what, "no vertex cache hit (hits=%lu misses=%lu)", c->hits, c->misses);
                expect(c->hits > 0, c->name, what);
                snprintf(what, sizeof what, "a distinct vertex was not transformed in its draw "
                         "(misses=%lu distinct=%u)", c->misses, distinct);
                expect(c->misses >= distinct, c->name, what);
                snprintf(what, sizeof what, "hits+misses=%lu, uses=%u", c->hits + c->misses, uses);
                expect(c->hits + c->misses == uses && c->bypasses == 0, c->name, what);
            } else {
                expect(c->hits == 0 && c->misses == 0 && c->bypasses == 0, c->name,
                       "the disabled cache counted");
            }
        }
        memcpy(fb[run], SR_HOST(VC_FB), (size_t)PIXELS * 4u);
        const uint16_t *depth_buffer = ge_zbuf_ptr();
        uint32_t depth_stride = ge_zbuf_stride();
        expect(depth_buffer && depth_stride == 128u, "vertex_cache", "no depth buffer for the target");
        for (uint32_t y = 0; y < 128u; y++)
            for (uint32_t x = 0; x < 128u; x++)
                zb[run][(size_t)y * 128u + x] = depth_buffer ? depth_buffer[(size_t)y * depth_stride + x] : 0u;
        profile[run] = snapshot();
        expect_consistent(cache_on ? "vertex_cache_on" : "vertex_cache_off", &profile[run]);
    }
    env_set("SR_GE_VERTEX_CACHE_DISABLE", NULL);
    ge_vertex_cache_reload_env();   /* anything after this sees the cache on */

    expect(profile[0].primitive_profile_vertex_cache_hits == total_hits[0] &&
           profile[0].primitive_profile_actual_transformed_vertices == total_misses[0] &&
           total_hits[0] + total_misses[0] == total_uses,
           "vertex_cache_on", "the profile's cache hits and transforms are not the cache's counts");
    expect(profile[1].primitive_profile_vertex_cache_hits == 0 &&
           profile[1].primitive_profile_actual_transformed_vertices == total_uses,
           "vertex_cache_off", "with the cache off the profile must transform every use");
    /* A hit does no decode, transform or lighting, so the sparse profile extrapolates its
     * samples (drawn from the misses) over the misses alone. */
    for (int run = 0; run < 2; run++) {
        uint64_t want = run == 0 ? total_misses[0] : total_uses;
        char what[200];
        snprintf(what, sizeof what, "eligible fetch/transform/lighting %" PRIu64 "/%" PRIu64 "/%"
                 PRIu64 ", want %" PRIu64 " each",
                 profile[run].primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE],
                 profile[run].primitive_profile_eligible[GE_PRIM_PROFILE_TRANSFORM],
                 profile[run].primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING], want);
        expect(profile[run].primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE] == want &&
               profile[run].primitive_profile_eligible[GE_PRIM_PROFILE_TRANSFORM] == want &&
               profile[run].primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING] == want,
               run == 0 ? "vertex_cache_on" : "vertex_cache_off", what);
    }

    unsigned long fb_diff = 0, z_diff = 0, drawn = 0, depth = 0;
    for (uint32_t i = 0; i < PIXELS; i++) {
        if (fb[0][i] != fb[1][i]) fb_diff++;
        if (zb[0][i] != zb[1][i]) z_diff++;
        if (fb[1][i] != VC_CLEAR) drawn++;
        if (zb[1][i]) depth++;
    }
    char what[200];
    snprintf(what, sizeof what, "cache on and off differ: %lu framebuffer pixels, %lu depth values",
             fb_diff, z_diff);
    expect(fb_diff == 0 && z_diff == 0, "vertex_cache", what);
    snprintf(what, sizeof what, "too little drawn to compare (%lu pixels, %lu depth values)",
             drawn, depth);
    expect(drawn > 1000u && depth > 1000u, "vertex_cache", what);
    printf("VERTEX_CACHE strip_cache=%s hits=%lu misses=%lu uses=%u drawn=%lu depth=%lu "
           "differing=%lu\n", strip_cache ? "on" : "off", total_hits[0], total_misses[0],
           total_uses, drawn, depth, fb_diff + z_diff);
    free(fb[0]); free(fb[1]); free(zb[0]); free(zb[1]);
}

/* ---- Vertex cache across a state change ----
 *
 * Each pair draws the same vertices at the same addresses twice, with one input of the
 * transform changed in between: the vertex bytes, a matrix (view, projection, bone, texgen),
 * a light, the material, the vertex type, the morph weights, the viewport, the texture scale
 * or the fog range. The second draw must transform every distinct vertex again (no hit may
 * come from the first draw), and its colour and depth must equal the same draw with the cache
 * off. The change must be visible: with the cache off, the second draw's image differs from
 * the first's, so a stale vertex could not hide. Each draw is made on a cleared target. */

/* Two triangles per quad over the whole 16x16 grid (or the skinned grid): 450 triangles. */
static uint16_t s_vc_u16_grid[15 * 15 * 6];

static uint8_t s_vc_saved[VC_PLAIN_N * VC_PLAIN_STRIDE + VC_SKIN_N * 2u * VC_SKIN_ONE];

static void vc_save_vertices(void) {
    memcpy(s_vc_saved, SR_HOST(VC_PLAIN), (size_t)VC_PLAIN_N * VC_PLAIN_STRIDE);
    memcpy(s_vc_saved + (size_t)VC_PLAIN_N * VC_PLAIN_STRIDE, SR_HOST(VC_SKIN), (size_t)VC_SKIN_N * 2u * VC_SKIN_ONE);
}

static void vc_restore_vertices(void) {
    memcpy(SR_HOST(VC_PLAIN), s_vc_saved, (size_t)VC_PLAIN_N * VC_PLAIN_STRIDE);
    memcpy(SR_HOST(VC_SKIN), s_vc_saved + (size_t)VC_PLAIN_N * VC_PLAIN_STRIDE, (size_t)VC_SKIN_N * 2u * VC_SKIN_ONE);
}

/* The guest rewrites the grid's colours and depths in place between the draws. */
static void vc_change_vertex_data(void) {
    for (unsigned i = 0; i < 256u; i++) {
        uint8_t *p = SR_HOST(VC_PLAIN + i * VC_PLAIN_STRIDE);
        uint32_t color;
        float z;
        memcpy(&color, p + 8u, 4);
        memcpy(&z, p + 32u, 4);
        color ^= 0x00FF00FFu;
        z += 0.4f;
        memcpy(p + 8u, &color, 4);
        memcpy(p + 32u, &z, 4);
    }
}
static void vc_change_view(void) { vc_matrix43(0x3C, 0x3D, 0.25f, 0.1f, -0.05f); }
static void vc_change_proj(void) {
    static const float wider[16] = {
        0.8f, 0, 0, 0,  0, 0.8f, 0, 0,  0, 0, -101.0f / 99.0f, -1,  0, 0, -200.0f / 99.0f, 0,
    };
    matrix(0x3E, 0x3F, wider, 16);
}
static void vc_change_light_position(void) { W(0x63, f24(-0.7f)); W(0x64, f24(-0.2f)); W(0x65, f24(-2.0f)); }
static void vc_change_light_colour(void) { W(0x93, 0xF02010); }
static void vc_change_light_enable(void) { W(0x18, 0); }
static void vc_change_material_ambient(void) { W(0x55, 0xA02060); }
static void vc_change_material_specular(void) { W(0x57, 0x2040F0); W(0x5B, f24(3.0f)); }
static void vc_change_material_update(void) { W(0x53, 1); }   /* ambient, not diffuse, from the vertex colour */
static void vc_change_morph_weights(void) { W(0x2C, f24(0.1f)); W(0x2D, f24(0.9f)); }
static void vc_change_bones(void) {
    static const float bones[24] = {
        0.8f, -0.3f, 0,  0.3f, 0.8f, 0,  0, 0, 1,  -0.1f, 0.1f, 0,
        1, 0, 0,  0, 1, 0,  0, 0, 1,  0.2f, 0.15f, -0.1f,
    };
    matrix(0x2A, 0x2B, bones, 24);
}
static void vc_change_texgen(void) {
    static const float tgen[12] = { -0.2f, 0.4f, 0, 0.3f, 0.1f, 0, 0.05f, -0.2f, -1, 0.1f, 0.6f, 0 };
    matrix(0x40, 0x41, tgen, 12);
}
static void vc_change_viewport(void) { W(0x42, f24(48.0f)); W(0x43, f24(-52.0f)); }
static void vc_change_tex_scale(void) { W(0x48, f24(2.5f)); W(0x4A, f24(0.3f)); }
static void vc_change_fog(void) { W(0xCD, f24(4.0f)); W(0xCE, f24(0.6f)); }

/* VT_VC_PLAIN with a 5650 colour: its field aligns the normal at the same offset, so the
 * stride stays 36 and every vertex keeps its address under the new type. */
#define VT_VC_PLAIN_5650 ((VT_VC_PLAIN & ~(7u << 2)) | (4u << 2))

typedef struct {
    const char *name;
    int skin;                 /* the skinned, morphed indexed list instead of the plain one */
    uint32_t tex_map_mode;
    void (*change)(void);     /* written before the second draw; NULL: only the vertex type */
    uint32_t vtype_second;    /* 0: the same vertex type as the first draw */
} VcChange;

static void vc_snap(uint32_t *fb, uint16_t *zb) {
    memcpy(fb, SR_HOST(VC_FB), (size_t)128u * 128u * 4u);
    const uint16_t *depth_buffer = ge_zbuf_ptr();
    uint32_t depth_stride = ge_zbuf_stride();
    for (uint32_t y = 0; y < 128u; y++)
        for (uint32_t x = 0; x < 128u; x++)
            zb[(size_t)y * 128u + x] = depth_buffer ? depth_buffer[(size_t)y * depth_stride + x] : 0u;
}

static void test_ge_vertex_cache_changes(void) {
    static const VcChange changes[] = {
        { "vertex_cache_change[vertex-data]", 0, 0, vc_change_vertex_data, 0 },
        { "vertex_cache_change[view-matrix]", 0, 0, vc_change_view, 0 },
        { "vertex_cache_change[projection-matrix]", 0, 0, vc_change_proj, 0 },
        { "vertex_cache_change[light-position]", 0, 0, vc_change_light_position, 0 },
        { "vertex_cache_change[light-colour]", 0, 0, vc_change_light_colour, 0 },
        { "vertex_cache_change[light-enable]", 0, 0, vc_change_light_enable, 0 },
        { "vertex_cache_change[material-ambient]", 0, 0, vc_change_material_ambient, 0 },
        { "vertex_cache_change[material-specular]", 0, 0, vc_change_material_specular, 0 },
        { "vertex_cache_change[material-update]", 0, 0, vc_change_material_update, 0 },
        { "vertex_cache_change[vertex-type]", 0, 0, NULL, VT_VC_PLAIN_5650 | VT_INDEX16 },
        { "vertex_cache_change[morph-weights]", 1, 0, vc_change_morph_weights, 0 },
        { "vertex_cache_change[bone-matrix]", 1, 0, vc_change_bones, 0 },
        { "vertex_cache_change[texgen-matrix]", 0, 1u, vc_change_texgen, 0 },
        { "vertex_cache_change[viewport]", 0, 0, vc_change_viewport, 0 },
        { "vertex_cache_change[texture-scale]", 0, 0, vc_change_tex_scale, 0 },
        { "vertex_cache_change[fog-range]", 0, 0, vc_change_fog, 0 },
    };
    enum { N = sizeof changes / sizeof changes[0], PIXELS = 128 * 128 };
    /* [run][change]: the second draw's image; [change]: the first draw's with the cache off. */
    uint32_t *fb2 = (uint32_t *)malloc((size_t)2u * N * PIXELS * 4u), *fb1 = (uint32_t *)malloc((size_t)N * PIXELS * 4u);
    uint16_t *zb2 = (uint16_t *)malloc((size_t)2u * N * PIXELS * 2u), *zb1 = (uint16_t *)malloc((size_t)N * PIXELS * 2u);
    if (!fb2 || !fb1 || !zb2 || !zb1) {
        expect(0, "vertex_cache_change", "no memory for the snapshots");
        free(fb2); free(fb1); free(zb2); free(zb1);
        return;
    }
    vc_fill();
    vc_quads(0, 15, 0, 15, s_vc_u16_grid);
    vc_save_vertices();
    unsigned long second_hits = 0;
    for (int run = 0; run < 2; run++) {
        int cache_on = run == 0;
        env_set("SR_GE_VERTEX_CACHE_DISABLE", cache_on ? NULL : "1");
        ge_vertex_cache_reload_env();
        for (unsigned k = 0; k < N; k++) {
            const VcChange *ch = &changes[k];
            VcCase draw = ch->skin
                ? (VcCase){ ch->name, VT_VC_SKIN | VT_INDEX16, VC_SKIN, 3, 1350, s_vc_u16_grid,
                            ch->tex_map_mode, 0.0f, 0, 0, 0, 0 }
                : (VcCase){ ch->name, VT_VC_PLAIN | VT_INDEX16, VC_PLAIN, 3, 1350, s_vc_u16_grid,
                            ch->tex_map_mode, 0.0f, 0, 0, 0, 0 };
            vc_restore_vertices();
            vc_clear();
            s_vc_change = NULL;
            vc_run_case(&draw);
            if (!cache_on) vc_snap(fb1 + (size_t)k * PIXELS, zb1 + (size_t)k * PIXELS);
            vc_clear();
            if (ch->vtype_second) draw.vtype = ch->vtype_second;
            s_vc_change = ch->change;
            vc_run_case(&draw);
            s_vc_change = NULL;
            vc_snap(fb2 + ((size_t)run * N + k) * PIXELS, zb2 + ((size_t)run * N + k) * PIXELS);
            if (cache_on) {
                char what[160];
                unsigned distinct = vc_distinct(&draw), uses = vc_uses(&draw, 1);
                snprintf(what, sizeof what, "the second draw reused a vertex of the first "
                         "(misses=%lu distinct=%u)", draw.misses, distinct);
                expect(draw.misses >= distinct, ch->name, what);
                snprintf(what, sizeof what, "hits+misses=%lu, uses=%u", draw.hits + draw.misses, uses);
                expect(draw.hits + draw.misses == uses && draw.bypasses == 0, ch->name, what);
                second_hits += draw.hits;
            }
        }
    }
    vc_restore_vertices();
    env_set("SR_GE_VERTEX_CACHE_DISABLE", NULL);
    ge_vertex_cache_reload_env();   /* anything after this sees the cache on */

    unsigned long total_diff = 0;
    for (unsigned k = 0; k < N; k++) {
        const uint32_t *on = fb2 + (size_t)k * PIXELS, *off = fb2 + ((size_t)N + k) * PIXELS;
        const uint16_t *zon = zb2 + (size_t)k * PIXELS, *zoff = zb2 + ((size_t)N + k) * PIXELS;
        const uint32_t *first = fb1 + (size_t)k * PIXELS;
        const uint16_t *zfirst = zb1 + (size_t)k * PIXELS;
        unsigned long diff = 0, changed = 0, drawn = 0;
        for (uint32_t i = 0; i < PIXELS; i++) {
            if (on[i] != off[i] || zon[i] != zoff[i]) diff++;
            if (off[i] != first[i] || zoff[i] != zfirst[i]) changed++;
            if (off[i] != VC_CLEAR) drawn++;
        }
        char what[200];
        snprintf(what, sizeof what, "cache on and off differ after the change: %lu pixels", diff);
        expect(diff == 0, changes[k].name, what);
        snprintf(what, sizeof what, "the change is not visible (%lu pixels changed, %lu drawn)", changed, drawn);
        expect(changed > 100u && drawn > 1000u, changes[k].name, what);
        total_diff += diff;
    }
    printf("VERTEX_CACHE_CHANGES changes=%u second_draw_hits=%lu differing=%lu\n", (unsigned)N,
           second_hits, total_diff);
    free(fb2); free(fb1); free(zb2); free(zb1);
}

/* ---- A draw that renders over its own vertices ----
 *
 * The colour target of a 450-triangle indexed draw is placed so that its rows cover the
 * draw's own vertex buffer: in RAM (render-to-RAM, plain-RAM vertices) and in VRAM (VRAM
 * vertices), each at three row offsets. Pixels of earlier triangles then rewrite vertices that
 * later triangles read again, so a vertex cached before the rewrite would differ from a fresh
 * transform. Every vertex must bypass the cache, the target (vertices included) must be
 * byte-identical with the cache on and off, and the draw must actually have rewritten some
 * vertex bytes. ge-vertex-cache-mutants requires mutant 3 (VRAM vertices cached) to fail the
 * VRAM case and mutant 4 (cached while rendering to RAM) the RAM case, by differing bytes. */

/* The VRAM case's vertices, with its targets 44 to 60 rows (22-30 KiB) below them: clear of
 * the colour target, and of the depth surface's guest span (VC_ZB, 128 x 272 x 2 bytes), which
 * a depth writeback may fill. */
#define VC_VRAM_OVER_VERTS 0x041C0000u

static uint32_t s_vc_target;

static void vc_change_target(void) {
    W(0x9C, s_vc_target & 0xFFFFFFu);
    W(0x9D, ((s_vc_target >> 8) & 0xFF0000u) | 128u);
}

static void test_ge_vertex_cache_overwrite(void) {
    static const uint32_t rows[] = { 44u, 52u, 60u };
    enum { R = sizeof rows / sizeof rows[0], REGION = 128 * 128 * 4 };
    static const struct { const char *name; uint32_t vaddr; } kinds[2] = {
        { "vertex_cache_overwrite[ram-target]", VC_PLAIN },
        { "vertex_cache_overwrite[vram-target]", VC_VRAM_OVER_VERTS },
    };
    uint8_t *saved = (uint8_t *)malloc((size_t)2u * R * REGION);
    uint8_t *after = (uint8_t *)malloc((size_t)2u * 2u * R * REGION);   /* [run][kind][row] */
    if (!saved || !after) {
        expect(0, "vertex_cache_overwrite", "no memory for the snapshots");
        free(saved); free(after);
        return;
    }
    vc_fill();
    vc_quads(0, 15, 0, 15, s_vc_u16_grid);
    memcpy(SR_HOST(VC_VRAM_OVER_VERTS), SR_HOST(VC_PLAIN), (size_t)256u * VC_PLAIN_STRIDE);
    for (unsigned k = 0; k < 2u; k++)
        for (unsigned r = 0; r < R; r++)
            memcpy(saved + ((size_t)k * R + r) * REGION, SR_HOST(kinds[k].vaddr - rows[r] * 512u), REGION);

    for (int run = 0; run < 2; run++) {
        int cache_on = run == 0;
        env_set("SR_GE_VERTEX_CACHE_DISABLE", cache_on ? NULL : "1");
        ge_vertex_cache_reload_env();
        for (unsigned k = 0; k < 2u; k++)
            for (unsigned r = 0; r < R; r++) {
                VcCase draw = { kinds[k].name, VT_VC_PLAIN | VT_INDEX16, kinds[k].vaddr, 3, 1350,
                                s_vc_u16_grid, 0, 0.0f, k == 1u, 0, 0, 0 };
                s_vc_target = kinds[k].vaddr - rows[r] * 512u;
                vc_clear();   /* the depth buffer; the colour it clears is elsewhere */
                memcpy(SR_HOST(s_vc_target), saved + ((size_t)k * R + r) * REGION, REGION);
                s_vc_change = vc_change_target;
                vc_run_case(&draw);
                s_vc_change = NULL;
                memcpy(after + (((size_t)run * 2u + k) * R + r) * REGION, SR_HOST(s_vc_target), REGION);
                if (cache_on) {
                    char what[160];
                    unsigned uses = vc_uses(&draw, 1);
                    snprintf(what, sizeof what, "a vertex of a draw over its own vertices went through "
                             "the cache (hits=%lu misses=%lu bypasses=%lu uses=%u)",
                             draw.hits, draw.misses, draw.bypasses, uses);
                    expect(draw.hits == 0 && draw.misses == 0 && draw.bypasses == uses, draw.name, what);
                }
            }
    }
    for (unsigned k = 0; k < 2u; k++)
        for (unsigned r = 0; r < R; r++)
            memcpy(SR_HOST(kinds[k].vaddr - rows[r] * 512u), saved + ((size_t)k * R + r) * REGION, REGION);
    env_set("SR_GE_VERTEX_CACHE_DISABLE", NULL);
    ge_vertex_cache_reload_env();   /* anything after this sees the cache on */

    for (unsigned k = 0; k < 2u; k++) {
        unsigned long diff = 0, rewritten = 0;
        for (unsigned r = 0; r < R; r++) {
            const uint8_t *on = after + ((size_t)k * R + r) * REGION;
            const uint8_t *off = after + (((size_t)2u + k) * R + r) * REGION;
            const uint8_t *orig = saved + ((size_t)k * R + r) * REGION;
            for (uint32_t i = 0; i < REGION; i++)
                if (on[i] != off[i]) diff++;
            for (size_t i = (size_t)rows[r] * 512u; i < (size_t)rows[r] * 512u + (size_t)256u * VC_PLAIN_STRIDE; i++)
                if (off[i] != orig[i]) rewritten++;
        }
        char what[200];
        snprintf(what, sizeof what, "cache on and off differ: %lu target bytes", diff);
        expect(diff == 0, kinds[k].name, what);
        snprintf(what, sizeof what, "the draw rewrote none of its own vertex bytes (%lu)", rewritten);
        expect(rewritten > 1000u, kinds[k].name, what);
        printf("VERTEX_CACHE_OVERWRITE %s rewritten_vertex_bytes=%lu differing=%lu\n", kinds[k].name,
               rewritten, diff);
    }
    free(saved); free(after);
}

/* ---- A VRAM target wide enough to reach main RAM ----
 *
 * GE_FRAMEBUFWIDTH keeps 16 bits, so a VRAM colour target 65535 pixels wide puts its last rows
 * past 0x08000000, where plain-RAM vertices are cacheable. The target's row 271 is placed on
 * the vertices of a 60-triangle indexed draw (grid rows 0 to 2, 48 vertices, 1728 bytes inside
 * the row's 2048 bytes), the scissor keeps the draw to that row, and depth is off. Triangles of
 * the first grid row write over vertices the second row reads again. The draw must bypass the
 * cache (the target is in VRAM, but its rows reach main RAM) and leave the same bytes with the
 * cache on and off. ge-vertex-cache-mutants requires mutant 5 (that bound dropped) to fail here
 * by differing bytes. */

#define VC_WIDE_VERTS 0x08400000u
#define VC_WIDE_WIDTH 65535u
#define VC_WIDE_ROW   271u
#define VC_WIDE_FB    (VC_WIDE_VERTS - VC_WIDE_ROW * VC_WIDE_WIDTH * 4u)   /* 0x0404043C */
#define VC_WIDE_BYTES 2048u                                               /* 512 columns of 8888 */

static uint16_t s_vc_wide_indices[180];

static void vc_change_wide_target(void) {
    W(0x9C, VC_WIDE_FB & 0xFFFFFFu);
    W(0x9D, ((VC_WIDE_FB >> 8) & 0xFF0000u) | VC_WIDE_WIDTH);
    W(0xD4, VC_WIDE_ROW << 10);
    W(0xD5, (VC_WIDE_ROW << 10) | 511u);
    W(0x42, f24(400.0f)); W(0x43, f24(-60.0f));          /* the grid's rows 0 to 2 cross row 271 */
    W(0x45, f24(256.0f)); W(0x46, f24(247.0f));
    W(0x23, 0); W(0xE7, 1);                              /* no depth test, no depth writes */
}

static void test_ge_vertex_cache_overwrite_wide(void) {
    const char *name = "vertex_cache_overwrite[wide-vram-target]";
    uint8_t saved[VC_WIDE_BYTES], after[2][VC_WIDE_BYTES];
    vc_fill();
    vc_quads(0, 2, 0, 15, s_vc_wide_indices);            /* 30 quads over vertices 0 to 47 */
    memset(SR_HOST(VC_WIDE_VERTS), 0, VC_WIDE_BYTES);
    memcpy(SR_HOST(VC_WIDE_VERTS), SR_HOST(VC_PLAIN), (size_t)48u * VC_PLAIN_STRIDE);
    memcpy(saved, SR_HOST(VC_WIDE_VERTS), VC_WIDE_BYTES);
    for (int run = 0; run < 2; run++) {
        int cache_on = run == 0;
        env_set("SR_GE_VERTEX_CACHE_DISABLE", cache_on ? NULL : "1");
        ge_vertex_cache_reload_env();
        VcCase draw = { name, VT_VC_PLAIN | VT_INDEX16, VC_WIDE_VERTS, 3, 180, s_vc_wide_indices, 0, 0.0f,
                        0, 0, 0, 0 };
        memcpy(SR_HOST(VC_WIDE_VERTS), saved, VC_WIDE_BYTES);
        s_vc_change = vc_change_wide_target;
        vc_run_case(&draw);
        s_vc_change = NULL;
        memcpy(after[run], SR_HOST(VC_WIDE_VERTS), VC_WIDE_BYTES);
        if (cache_on) {
            char what[160];
            snprintf(what, sizeof what, "a vertex of a draw whose VRAM target reaches main RAM went "
                     "through the cache (hits=%lu misses=%lu bypasses=%lu uses=180)",
                     draw.hits, draw.misses, draw.bypasses);
            expect(draw.hits == 0 && draw.misses == 0 && draw.bypasses == 180u, name, what);
        }
    }
    memcpy(SR_HOST(VC_WIDE_VERTS), saved, VC_WIDE_BYTES);
    env_set("SR_GE_VERTEX_CACHE_DISABLE", NULL);
    ge_vertex_cache_reload_env();   /* anything after this sees the cache on */

    unsigned long diff = 0, rewritten = 0;
    for (uint32_t i = 0; i < VC_WIDE_BYTES; i++) {
        if (after[0][i] != after[1][i]) diff++;
        if (i < 48u * VC_PLAIN_STRIDE && after[1][i] != saved[i]) rewritten++;
    }
    char what[200];
    snprintf(what, sizeof what, "cache on and off differ: %lu target bytes", diff);
    expect(diff == 0, name, what);
    snprintf(what, sizeof what, "the draw rewrote none of its own vertex bytes (%lu)", rewritten);
    expect(rewritten > 100u, name, what);
    printf("VERTEX_CACHE_OVERWRITE %s rewritten_vertex_bytes=%lu differing=%lu\n", name, rewritten, diff);
}

/* ---- List words in VRAM (#3288) ----
 *
 * A display list in VRAM, read through ge.c's list window and again with it off
 * (SR_GE_LIST_WINDOW_DISABLE, the per-word load of every word). The skinned case: 160 small
 * lit, fogged, textured, skinned and morphed PRIMs (indexed lists with shared indices and
 * strips), with the bone matrices rewritten before every PRIM, the world matrix, the material
 * and the vertex type between them, CALLs into a VRAM and a RAM sub-list, run once with no
 * backend and once with a backend stand-in that says renderer bytes are pending (so every
 * window is checked with the backend). The colour, the depth and the whole GE state must be the
 * same with the window on and off, and with it on the list's VRAM words must cost at most one
 * check per eight words, where the per-word load costs one each. The depth case: list words in
 * a depth surface the list's own clear rewrites (the new bytes live in ge.c's depth buffer
 * until a load materializes them), reached across a draw, from a window that ends past them,
 * and by a JUMP back below an open window: each must read the depth the clear wrote. The
 * backend cases (test_ge_list_window_backend) cover the other commands that drop the window
 * and the window's last word. */

#define LW_LIST      0x04100000u   /* the skinned case's list, in VRAM */
#define LW_VSUB      0x04140000u   /* a VRAM sub-list it CALLs */
#define LW_RSUB      0x08560000u   /* a RAM sub-list it CALLs */
#define LW_INDICES   0x08561000u
#define LW_VERTS     0x08568000u   /* through-mode sprite corners of the depth case */
#define LW_P         0x04170000u   /* the depth case's list, in VRAM */
#define LW_ZR        0x041D0000u   /* its first depth surface (128 wide, 16-bit) */
#define LW_J         (LW_ZR - 16u) /* four list words just below that surface */
#define LW_M         0x08080808u   /* JUMP 0x080808 with BASE 0x08: what the cleared words say */
#define LW_RED1      0x08564000u
#define LW_Q         0x04160000u
#define LW_RED2      0x04150000u
#define LW_ZB3       0x04060000u   /* its second depth surface; cleared to 0x0C0C (END) */
#define LW_GREEN     0xFF00FF00u
#define LW_RED       0xFF0000FFu
#define VT_LW_SPRITE ((7u << 2) | (2u << 7) | (1u << 23))

static unsigned s_lw_reads;
static int lw_vram_read(uint32_t addr, uint32_t bytes) { (void)addr; (void)bytes; s_lw_reads++; return 1; }
static int lw_vram_quiet(uint32_t addr, uint32_t bytes) { (void)addr; (void)bytes; return 1; }
static int lw_vram_pending(void) { return 1; }

static void lw_bones(unsigned k) {
    float b[24];
    for (unsigned j = 0; j < 2u; j++) {
        float a = 0.13f * (float)k + 0.7f * (float)j, c = cosf(a), s = sinf(a);
        float m[12] = { c, s, 0.05f * (float)j, -s, c, 0, 0, 0.1f * s, 1,
                        0.02f * (float)(k % 7u), -0.03f * (float)(k % 5u), 0.01f * (float)j };
        memcpy(b + 12u * j, m, sizeof m);
    }
    matrix(0x2A, 0x2B, b, 24);
}

/* The skinned case's list at LW_LIST, its sub-lists and indices. */
static void lw_build_skinned(unsigned stride) {
    /* Both grids have 64 KiB each. The widest copy ends at 512 * 88 bytes. */
    if (stride > 16u) {
        memcpy(SR_HOST(VC_PLAIN + stride * VC_PLAIN_STRIDE), SR_HOST(VC_PLAIN + 16u * VC_PLAIN_STRIDE),
               240u * VC_PLAIN_STRIDE);
        memcpy(SR_HOST(VC_SKIN + stride * 2u * VC_SKIN_ONE), SR_HOST(VC_SKIN + 16u * 2u * VC_SKIN_ONE),
               240u * 2u * VC_SKIN_ONE);
    }
    s_pc = LW_VSUB;
    W(0x63, f24(-0.6f)); W(0x64, f24(0.4f)); W(0x65, f24(-1.5f));   /* light 0 position */
    W(0x93, 0x30C060);                                             /* light 1 diffuse */
    W(0x0B, 0);                                                    /* RET */
    s_pc = LW_RSUB;
    W(0x48, f24(1.5f)); W(0x4A, f24(0.125f));                      /* texture scale/offset */
    W(0x0B, 0);
    s_pc = LW_LIST;
    vc_state();
    for (unsigned k = 0; k < 160u; k++) {
        lw_bones(k);
        if (k % 4u == 0u) vc_matrix43(0x3A, 0x3B, 0.05f * (float)k, 0.01f * (float)(k % 9u), -0.02f);
        if (k % 3u == 0u) W(0x55, 0x204060u + 0x030507u * k);       /* material ambient */
        if (k % 16u == 5u) { W(0x10, 0x040000); W(0x0A, LW_VSUB & 0xFFFFFFu); }   /* CALL VRAM */
        if (k % 16u == 9u) { W(0x10, 0x080000); W(0x0A, LW_RSUB & 0xFFFFFFu); }   /* CALL RAM */
        W(0x10, 0x080000);                                         /* BASE for VADDR and IADDR */
        unsigned r = (k * 5u) % 14u, c = (k * 3u) % 13u;
        if (k % 3u == 2u) {                                        /* a plain strip, 8 vertices */
            W(0x12, VT_VC_PLAIN);
            prim(4u, 8u, VC_PLAIN + (r * 16u + c) * VC_PLAIN_STRIDE);
        } else {                                                   /* skinned, indexed, 2 quads */
            uint16_t q[12];
            uint32_t ia = LW_INDICES + k * 32u;
            unsigned n = vc_quads(r, 1u, c, 2u, q);
            for (unsigned i = 0; i < n; i++)
                if (q[i] >= (r + 1u) * 16u) q[i] += stride - 16u;
            memcpy(SR_HOST(ia), q, n * 2u);
            W(0x12, (k % 2u ? VT_VC_SKIN : VT_VC_PLAIN) | VT_INDEX16);
            W(0x02, ia & 0xFFFFFFu);
            prim(3u, n, k % 2u ? VC_SKIN : VC_PLAIN);
        }
    }
    W(0x0F, 0); W(0x0C, 0);                                        /* FINISH, END */
}

static void lw_run_skinned(int window, int hooked, uint32_t *fb, uint16_t *zb, GeState *state,
                           unsigned long *words, unsigned long *checks) {
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.vram_read = lw_vram_read;
    hooks.vram_read_quiet = lw_vram_quiet;
    hooks.vram_pending = lw_vram_pending;
    env_set("SR_GE_LIST_WINDOW_DISABLE", window ? NULL : "1");
    ge_list_window_reload_env();
    vc_clear();
    lw_build_skinned(16);   /* after the clear: its depth switch writes back the last surface */
    if (hooked) ge_set_gpu_hooks(&hooks);
    unsigned long w0 = g_ge_list_vram_words, c0 = g_ge_list_vram_checks;
    expect(ge_run_list(LW_LIST, 0) == 0, "list_window[skinned]", "list did not reach END");
    *words = g_ge_list_vram_words - w0;
    *checks = g_ge_list_vram_checks - c0;
    if (hooked) ge_set_gpu_hooks(NULL);
    vc_snap(fb, zb);
    memcpy(state, ge_state_ptr(), sizeof *state);
}

static void test_ge_list_window_skinned(int strip_cache) {
    enum { PIXELS = 128 * 128 };
    uint32_t *fb = (uint32_t *)malloc((size_t)4u * PIXELS * 4u);
    uint16_t *zb = (uint16_t *)malloc((size_t)4u * PIXELS * 2u);
    GeState *state = (GeState *)malloc(4u * sizeof(GeState));
    if (!fb || !zb || !state) {
        expect(0, "list_window[skinned]", "no memory for the snapshots");
        free(fb); free(zb); free(state);
        return;
    }
    vc_fill();
    unsigned long words[4], checks[4];
    for (int leg = 0; leg < 4; leg++) {   /* (window on, off) x (no backend, backend) */
        lw_run_skinned(!(leg & 1), leg >> 1, fb + (size_t)leg * PIXELS, zb + (size_t)leg * PIXELS,
                       &state[leg], &words[leg], &checks[leg]);
    }
    env_set("SR_GE_LIST_WINDOW_DISABLE", NULL);
    ge_list_window_reload_env();
    for (int pair = 0; pair < 2; pair++) {
        const char *name = pair ? "list_window[skinned-backend]" : "list_window[skinned]";
        int on = 2 * pair, off = 2 * pair + 1;
        unsigned long fb_diff = 0, z_diff = 0, drawn = 0;
        for (size_t i = 0; i < PIXELS; i++) {
            if (fb[(size_t)on * PIXELS + i] != fb[(size_t)off * PIXELS + i]) fb_diff++;
            if (zb[(size_t)on * PIXELS + i] != zb[(size_t)off * PIXELS + i]) z_diff++;
            if (fb[(size_t)off * PIXELS + i] != VC_CLEAR) drawn++;
        }
        char what[200];
        snprintf(what, sizeof what, "window on and off differ: %lu framebuffer pixels, %lu depth values",
                 fb_diff, z_diff);
        expect(fb_diff == 0 && z_diff == 0, name, what);
        expect(memcmp(&state[on], &state[off], sizeof(GeState)) == 0, name,
               "window on and off leave different GE state");
        snprintf(what, sizeof what, "too little drawn to compare (%lu pixels)", drawn);
        expect(drawn > 2000u, name, what);
        snprintf(what, sizeof what, "the per-word load did not cost one check per VRAM word "
                 "(words=%lu checks=%lu)", words[off], checks[off]);
        expect(words[off] > 3000u && checks[off] == words[off], name, what);
        snprintf(what, sizeof what, "VRAM list words cost more than one check per eight words "
                 "(words=%lu checks=%lu)", words[on], checks[on]);
        expect(words[on] == words[off] && checks[on] * 8u <= words[on], name, what);
        printf("LIST_WINDOW %s words=%lu checks_on=%lu checks_off=%lu drawn=%lu differing=%lu\n",
               name, words[on], checks[on], checks[off], drawn, fb_diff + z_diff);
    }
    expect(s_lw_reads > 0u, "list_window[skinned-backend]", "the backend stand-in was never asked");
    /* #6164. Each of 107 indexed draws has six distinct corners. With the rolling pair
     * off, the vertex cache also sees each of the 53 strips of eight vertices. */
    for (unsigned stride = 256; stride <= 272; stride += 16) {
        vc_clear();
        lw_build_skinned(stride);
        unsigned long before = g_ge_vertex_cache_misses;
        run_list(LW_LIST, "vertex[rows]");
        unsigned long misses = g_ge_vertex_cache_misses - before;
        unsigned limit = 107u * 6u + (strip_cache ? 0u : 53u * 8u);
        char what[96];
        snprintf(what, sizeof what, "stride %u, %lu transforms for %u distinct corners", stride, misses, limit);
        expect(misses == limit, "vertex[rows]", what);
        vc_snap(fb + PIXELS, zb + PIXELS);
        expect(!memcmp(fb, fb + PIXELS, PIXELS * sizeof *fb) && !memcmp(zb, zb + PIXELS, PIXELS * sizeof *zb),
               "vertex[rows]", "moving the second row changed colour or depth");
    }
    free(fb); free(zb); free(state);
}

/* A clear-mode sprite over the 128x128 target writing depth z only, at LW_VERTS + slot. */
static uint32_t lw_clear_verts(unsigned slot, uint16_t z) {
    uint32_t a = LW_VERTS + slot * 32u;
    uint32_t v = depth_test_vertex(a, 0u, 0u, z, 0u);
    (void)depth_test_vertex(v, 128u, 128u, z, 0u);
    return a;
}

/* A 32x32 through-mode sprite at LW_VERTS + slot; slots 2, 3 and 4 do not overlap, so a
 * failure's counts say which marker was drawn. */
static uint32_t lw_sprite_verts(unsigned slot, uint32_t color) {
    uint32_t a = LW_VERTS + slot * 32u;
    uint16_t x = (uint16_t)(8u + 40u * (slot % 3u));
    uint32_t v = depth_test_vertex(a, x, 8u, 0u, color);
    (void)depth_test_vertex(v, (uint16_t)(x + 32u), 40u, 0u, color);
    return a;
}

/* A marker sprite list at `at` (BASE 0x08 for its vertices), then END. */
static void lw_marker(uint32_t at, uint32_t verts) {
    s_pc = at;
    W(0x10, 0x080000); W(0xD3, 0); W(0x12, VT_LW_SPRITE);
    prim(6u, 2u, verts);
    W(0x0C, 0);
}

static void lw_build_depth(void) {
    uint32_t clear_a = lw_clear_verts(0u, 0x0808u), clear_b = lw_clear_verts(1u, 0x0C0Cu);
    uint32_t green = lw_sprite_verts(2u, LW_GREEN), red1 = lw_sprite_verts(3u, LW_RED);
    uint32_t red2 = lw_sprite_verts(4u, LW_RED);
    lw_marker(LW_RED1, red1);
    lw_marker(LW_RED2, red2);
    /* The words the clears rewrite, as the guest left them: a JUMP to a red marker. */
    s_pc = LW_ZR; W(0x08, LW_RED1 & 0xFFFFFFu);      /* BASE 0x08 there */
    s_pc = LW_ZB3; W(0x08, LW_RED2 & 0xFFFFFFu);     /* BASE 0x04 there */
    /* P: set up the first surface and the clear, then JUMP to J. */
    s_pc = LW_P;
    vc_state();
    W(0x9E, LW_ZR & 0xFFFFFFu); W(0x9F, ((LW_ZR >> 8) & 0xFF0000u) | 128u);
    W(0x1E, 0); W(0x1F, 0); W(0x17, 0); W(0x23, 0); W(0xE7, 0);
    W(0x12, VT_LW_SPRITE);
    W(0xD3, 1u | 0x400u);                            /* clear depth only */
    W(0x10, 0x040000); W(0x08, LW_J & 0xFFFFFFu);
    /* J: the clear (depth 0x0808 over the surface: every word there becomes JUMP LW_M). */
    s_pc = LW_J;
    W(0x10, 0x080000);
    prim(6u, 2u, clear_a);
    W(0x00, 0);                                      /* NOP; the next word is LW_ZR */
    /* M: green marker, then on to Q. */
    s_pc = LW_M;
    W(0xD3, 0); W(0x12, VT_LW_SPRITE);
    prim(6u, 2u, green);
    W(0x10, 0x040000); W(0x08, LW_Q & 0xFFFFFFu);
    /* Q: the second surface, cleared to 0x0C0C (END), then JUMP back below this window. */
    s_pc = LW_Q;
    W(0x9E, LW_ZB3 & 0xFFFFFFu); W(0x9F, ((LW_ZB3 >> 8) & 0xFF0000u) | 128u);
    W(0x12, VT_LW_SPRITE); W(0xD3, 1u | 0x400u);
    W(0x10, 0x080000);
    prim(6u, 2u, clear_b);
    W(0x10, 0x040000); W(0x00, 0); W(0x08, LW_ZB3 & 0xFFFFFFu);
}

static void test_ge_list_window_depth(void) {
    enum { PIXELS = 128 * 128 };
    static uint32_t fb[2][PIXELS];
    unsigned long green[2] = { 0, 0 }, red[2] = { 0, 0 }, red1[2] = { 0, 0 }, red2[2] = { 0, 0 };
    for (int leg = 0; leg < 2; leg++) {
        env_set("SR_GE_LIST_WINDOW_DISABLE", leg ? "1" : NULL);
        ge_list_window_reload_env();
        vc_clear();
        lw_build_depth();
        expect(ge_run_list(LW_P, 0) == 0, "list_window[depth]", "list did not reach END");
        memcpy(fb[leg], SR_HOST(VC_FB), sizeof fb[leg]);
        for (size_t i = 0; i < PIXELS; i++) {
            if (fb[leg][i] == LW_GREEN) green[leg]++;
            if (fb[leg][i] == LW_RED) {
                red[leg]++;
                if (i % 128u < 48u) red1[leg]++;   /* slot 3, x 8..40: the word at LW_ZR */
                else red2[leg]++;                  /* slot 4, x 48..80: the word at LW_ZB3 */
            }
        }
    }
    env_set("SR_GE_LIST_WINDOW_DISABLE", NULL);
    ge_list_window_reload_env();
    char what[240];
    snprintf(what, sizeof what, "a list word read stale depth bytes (window on: green=%lu red1=%lu "
             "red2=%lu; off: green=%lu red1=%lu red2=%lu)", green[0], red1[0], red2[0],
             green[1], red1[1], red2[1]);
    expect(green[0] > 0u && red[0] == 0u && green[1] > 0u && red[1] == 0u, "list_window[depth]", what);
    expect(memcmp(fb[0], fb[1], sizeof fb[0]) == 0, "list_window[depth]", "window on and off differ");
    printf("LIST_WINDOW list_window[depth] green=%lu red=%lu\n", green[0], red[0]);
}

/* The window against a backend's pending bytes. The stand-in below owns one list word
 * (s_lwb_word): while it is pending, the guest bytes there are stale, vram_read_quiet says
 * so for any span holding it, and vram_read of it writes the backend's word over them. Each
 * command case runs, inside one window, a command that leaves the word pending (a sprite or
 * triangle the backend takes, a block transfer it takes, or a read of the trigger bytes, as
 * a Vulkan depth readback can dirty other VRAM) and then reaches the word: the window must
 * be dropped after that command, so the word is checked again and read back. The two end
 * cases have the word pending from the start, in the window's last word and in the word just
 * past it. The word sets the material colour: the backend's word green, the stale one red. */
#define LWB_LIST       0x04120000u   /* the case's list, in VRAM */
#define LWB_TRIG       0x04128000u   /* VRAM bytes whose read leaves the word pending */
#define LWB_TRIG_BYTES 256u
#define LWB_XFER_SRC   0x08566000u
#define LWB_XFER_DST   0x08566800u
#define LWB_STALE      0x0000FFu     /* material colours: red, as the guest left it */
#define LWB_FRESH      0x00FF00u     /* green, the backend's */

static uint32_t s_lwb_word;
static int s_lwb_pending;
static unsigned s_lwb_arms;

static int lwb_overlaps(uint32_t addr, uint32_t bytes, uint32_t lo, uint32_t n) {
    const uint32_t a = addr & 0x001FFFFFu, b = lo & 0x001FFFFFu;
    return a < b + n && b < a + bytes;
}

static void lwb_arm(void) {
    s_lwb_pending = 1;
    s_lwb_arms++;
    sr_vram_mark_renderer_pending();
}

static int lwb_vram_read(uint32_t addr, uint32_t bytes) {
    if (lwb_overlaps(addr, bytes, LWB_TRIG, LWB_TRIG_BYTES)) lwb_arm();
    if (s_lwb_pending && lwb_overlaps(addr, bytes, s_lwb_word, 4u)) {
        const uint32_t word = (0x55u << 24) | LWB_FRESH;   /* MATERIALAMBIENT green */
        memcpy(SR_HOST(s_lwb_word), &word, 4);
        s_lwb_pending = 0;
    }
    return 1;
}

static int lwb_vram_quiet(uint32_t addr, uint32_t bytes) {
    return !lwb_overlaps(addr, bytes, LWB_TRIG, LWB_TRIG_BYTES) &&
           !(s_lwb_pending && lwb_overlaps(addr, bytes, s_lwb_word, 4u));
}

static int lwb_vram_pending(void) { return 1; }
static int lwb_xfer(uint32_t startdata) { (void)startdata; lwb_arm(); return 1; }
static int lwb_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    (void)a; (void)b; (void)c; (void)persp; lwb_arm(); return 1;
}
static int lwb_sprite(const GeVtx *a, const GeVtx *b, int persp) {
    (void)a; (void)b; (void)persp; lwb_arm(); return 1;
}

enum { LWB_PRIM, LWB_VAP, LWB_BEZIER, LWB_SPLINE, LWB_BBOX, LWB_XFER, LWB_CLUT,
       LWB_END_LAST, LWB_END_PAST, LWB_CASES };

/* The case's list at LWB_LIST: the command, then the word (whose address it returns), END. */
static uint32_t lwb_build(int which) {
    memset(SR_HOST(LWB_TRIG), 0, LWB_TRIG_BYTES);   /* zero control points and vertices */
    s_pc = LWB_LIST;
    W(0x10, 0x080000); W(0x55, 0x808080u); W(0x23, 0); W(0xD3, 0);
    switch (which) {
        case LWB_PRIM:
            W(0x12, VT_LW_SPRITE);
            prim(6u, 2u, lw_sprite_verts(5u, LW_GREEN));
            break;
        case LWB_VAP:
            W(0x12, VT_LW_SPRITE); W(0xF6, 0x00FFFFFFu);
            immediate_vertex(6u, 10, 10);
            immediate_vertex(7u, 30, 30);
            break;
        case LWB_BEZIER: case LWB_SPLINE: case LWB_BBOX:
            W(0x12, 3u << 7);                          /* float position, transform mode */
            W(0x10, (LWB_TRIG >> 8) & 0xFF0000u); W(0x01, LWB_TRIG & 0xFFFFFFu);
            if (which == LWB_BBOX) {
                W(0x07, 4u);                           /* BOUNDINGBOX over 4 vertices */
            } else {
                W(0x36, (1u << 8) | 1u); W(0x37, 0);   /* PATCHDIVISION 1x1, triangles */
                W(which == LWB_BEZIER ? 0x05 : 0x06, 0x0404u);
            }
            break;
        case LWB_XFER:
            W(0xB2, LWB_XFER_SRC & 0xFFFFFFu); W(0xB3, ((LWB_XFER_SRC >> 8) & 0xFF0000u) | 64u);
            W(0xB4, LWB_XFER_DST & 0xFFFFFFu); W(0xB5, ((LWB_XFER_DST >> 8) & 0xFF0000u) | 64u);
            W(0xEB, 0); W(0xEC, 0); W(0xEE, (3u << 10) | 3u);
            W(0xEA, 0);                                /* TRANSFERSTART 16-bit, 4x4 */
            break;
        case LWB_CLUT:
            W(0xB0, LWB_TRIG & 0xFFFFFFu); W(0xB1, (LWB_TRIG >> 8) & 0xFF0000u);
            W(0xC4, 1u);                               /* LOADCLUT: one 32-byte block */
            break;
        default:                                       /* NOPs up to the window's end */
            while (s_pc < LWB_LIST + 256u - (which == LWB_END_LAST ? 4u : 0u)) W(0x00, 0);
            break;
    }
    const uint32_t word = s_pc;
    W(0x55, LWB_STALE);                                /* MATERIALAMBIENT red, as left */
    W(0x0F, 0); W(0x0C, 0);
    return word;
}

static void test_ge_list_window_backend(void) {
    static const char *const names[LWB_CASES] = {
        "list_window[after-prim]", "list_window[after-vap]", "list_window[after-bezier]",
        "list_window[after-spline]", "list_window[after-boundingbox]",
        "list_window[after-transfer]", "list_window[after-loadclut]",
        "list_window[end-last-word]", "list_window[end-past-window]",
    };
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.vram_read = lwb_vram_read;
    hooks.vram_read_quiet = lwb_vram_quiet;
    hooks.vram_pending = lwb_vram_pending;
    hooks.xfer = lwb_xfer;
    hooks.tri = lwb_tri;
    hooks.sprite = lwb_sprite;
    for (int which = 0; which < LWB_CASES; which++) {
        const int end_case = which >= LWB_END_LAST;
        for (int leg = 0; leg < 2; leg++) {   /* window on, then off */
            env_set("SR_GE_LIST_WINDOW_DISABLE", leg ? "1" : NULL);
            ge_list_window_reload_env();
            s_lwb_word = lwb_build(which);
            s_lwb_pending = end_case;
            s_lwb_arms = 0;
            ge_set_gpu_hooks(&hooks);
            sr_vram_mark_renderer_pending();
            const int ended = ge_run_list(LWB_LIST, 0) == 0;
            ge_set_gpu_hooks(NULL);
            const uint32_t material = ge_state_ptr()->material & 0xFFFFFFu;
            char what[200];
            expect(ended, names[which], "list did not reach END");
            snprintf(what, sizeof what, "the command never left the word pending (window %s)",
                     leg ? "off" : "on");
            expect(end_case || s_lwb_arms > 0u, names[which], what);
            snprintf(what, sizeof what, "a list word was read past the backend's pending bytes "
                     "(window %s: material 0x%06x, the backend's 0x%06x)", leg ? "off" : "on",
                     (unsigned)material, (unsigned)LWB_FRESH);
            expect(material == LWB_FRESH && !s_lwb_pending, names[which], what);
            if (!leg) printf("LIST_WINDOW %s material=0x%06x\n", names[which], (unsigned)material);
        }
    }
    env_set("SR_GE_LIST_WINDOW_DISABLE", NULL);
    ge_list_window_reload_env();
}

/* #3267. The oracle is ge.c's scalar read path. A clear leaves depth in software.
 * The backend stand-in owns just the last field and padding of the other vertex. */
static void test_vertex_vram_reads(void) {
    GeGpuHooks hooks = { .tri = hook_tri, .vram_read = lwb_vram_read,
                         .vram_read_quiet = lwb_vram_quiet, .vram_pending = lwb_vram_pending };
    for (int queued = 0; queued <= 1; queued++) {
        const char *name = queued ? "vertex[queued-tail]" : "vertex[software-depth]";
        uint32_t base = queued ? LWB_LIST : VC_ZB - 24u;
        depth_test_vertex(base + 24u, 8, 8, 123, LW_RED);
        vc_clear();
        expect(raw_depth_word(base + 32u) == 123, name, "stale depth missing");
        s_pc = VC_LIST;
        W(0x10, 0x040000); W(0x12, VT_LW_SPRITE); W(0x23, 0);
        prim(3, 3, base);
        W(0x0C, 0);
        s_hook_prims = 0;
        ge_set_gpu_hooks(&hooks);
        if (queued) {
            s_lwb_word = base + 32u;
            lwb_arm();
        }
        run_list(VC_LIST, name);
        ge_set_gpu_hooks(NULL);
        expect(s_hook_prims == 1 && s_hook_last_tri_c.z == (queued ? (float)LWB_FRESH : 0.0f),
               name, "the vertex used stale depth");
    }
}

/* Time 6400 small draws per round. Stop at the triangle hook, before rasterization. */
static void bench_frontend(uint32_t rounds, unsigned stride) {
    GeGpuHooks hooks = { .tri = hook_tri };
    configure(NULL, NULL, NULL, NULL);
    if (stride == 16) vc_fill();
    vc_clear();
    lw_build_skinned(stride);
    run_list(LW_LIST, "frontend");
    uint32_t fb[128 * 128];
    uint16_t zb[128 * 128];
    vc_snap(fb, zb);
    uint64_t hash = 0xCBF29CE484222325ull;
    for (unsigned i = 0; i < 128 * 128; i++)
        hash = (hash ^ fb[i] ^ ((uint64_t)zb[i] << 32)) * 0x100000001B3ull;
    ge_set_gpu_hooks(&hooks);
    s_hook_prims = 0;
    run_list(LW_LIST, "frontend");
    unsigned triangles = s_hook_prims;
    expect(triangles >= 600, "frontend", "too few triangles reached the hook");
    for (uint32_t r = 0; r < rounds; r++) {
        s_hook_prims = 0;
        unsigned long checks = g_ge_list_vram_checks;
        uint64_t start = bench_now_ns();
        for (unsigned i = 0; i < BENCH_RUNS_PER_ROUND; i++) run_list(LW_LIST, "frontend");
        uint64_t elapsed = bench_now_ns() - start;
        expect(s_hook_prims == triangles * BENCH_RUNS_PER_ROUND, "frontend", "triangle count changed");
        expect(g_ge_list_vram_checks - checks <= 200u * BENCH_RUNS_PER_ROUND,
               "frontend", "more than 200 list checks per 160 draws");
        printf("GE_FRONTEND stride=%u hash=%016" PRIx64 " draws=%u triangles=%u ns=%" PRIu64 "\n",
               stride, hash, 160u * BENCH_RUNS_PER_ROUND, s_hook_prims, elapsed);
    }
    ge_set_gpu_hooks(NULL);
}

static void test_ge_vertex_cache_benchmark(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = "/tmp";
    char path[512];
    int n = snprintf(path, sizeof path, "%s/nk_ge_ab_%llu.json", tmp,
                     (unsigned long long)sr_exec_now_ns());
    if (n < 0 || (size_t)n >= sizeof path) {
        expect(0, "vertex_cache_ab", "summary path does not fit");
        return;
    }
    env_set("SR_PERF", "1");
    env_set("SR_PERF_JSON", path);
    env_set("SR_PERF_WINDOWS", "1-2,3-4");
    env_set("SR_PERF_AB", "ge.vertex_cache");
    env_set("SR_PERF_RUN_ID", "synthetic-ge-ab");
    env_set("SR_GE_VERTEX_CACHE_DISABLE", NULL);
    ge_vertex_cache_reload_env();
    sr_perf_init();
    expect(sr_perf_windows_enabled, "vertex_cache_ab", "route windows are not armed");
    const uint8_t digest[32] = {0x12u};
    sr_perf_window_route_loaded(digest, 4u);

    VcCase draw = {"vertex_cache_ab", VT_VC_PLAIN | VT_INDEX8, VC_PLAIN, 3, 96,
                   s_vc_u8_list, 0u, 0.0f, 0, 0, 0, 0};
    enum { BYTES = 128 * 128 * 4 };
    static uint8_t reference[BYTES];
    vc_fill();
    vc_build_indices();
    vc_clear();
    sr_perf_window_step(1u, 1u, 100u, g_ge_vertex_cache_hits, 1, 0u);
    vc_run_case(&draw);
    sr_perf_window_step(2u, 2u, 200u, g_ge_vertex_cache_hits, 1, 0u);
    expect(draw.hits == 0, "vertex_cache_ab", "reference window used the vertex cache");
    memcpy(reference, SR_HOST(VC_FB), sizeof reference);

    vc_clear();
    sr_perf_window_step(3u, 3u, 300u, g_ge_vertex_cache_hits, 1, 0u);
    vc_run_case(&draw);
    sr_perf_window_step(4u, 4u, 400u, g_ge_vertex_cache_hits, 1, 0u);
    expect(draw.hits > 0, "vertex_cache_ab", "optimized window did not use the cache");
    expect(memcmp(reference, SR_HOST(VC_FB), sizeof reference) == 0,
           "vertex_cache_ab", "alternating cache arms changed the framebuffer");
    sr_perf_window_route_done();
    sr_perf_shutdown();
    remove(path);
}

#include "ge_public_recordings.h"

static int dc_submit(uint32_t list, int depth) {
    (void)depth;
    return ge_run_list(list, 0) == 0;
}

static int tr_submit(unsigned format) {
    (void)format;
    return ge_run_list(TR_LIST, 0) == 0;
}

/* #2808. gpu/depth/precision measures w where only z and a constant add to it: a small negative z term is cut off.
 * With an x or y term nobody has measured the sum, so it stays plain arithmetic (translated_w in ge.c). Here the
 * x term itself is too small to change w, and the depth still shows which sum was taken. */
static void test_w_with_an_x_term(void) {
    static const struct { int term; uint16_t depth; } cases[] = { { 11, 0x1234 }, { 3, 0x1233 }, { 7, 0x1233 } };
    const int16_t corners[] = { -32768, 32767, 0x6dcc, 32767, -32768, 0x6dcc };
    memcpy(SR_HOST(DC_V), corners, sizeof corners);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        DcTest t = {0};
        dc_begin(&t, "w with an x term", (int)i, 0, 240, -136, -32767.5f, 32767.5f, cases[i].depth);
        dc_word(&t, 0x3e, (uint32_t)cases[i].term);
        dc_float(&t, 0x3f, 1e-30f);
        dc_word(&t, 0x3e, 11);
        dc_float(&t, 0x3f, -.00002f);
        dc_word(&t, 0x23, 1);
        dc_word(&t, 0xde, 2);   /* equal */
        dc_prim(&t, 0x100, DC_V, 6, 2);
        dc_run(&t, 0);
        expect(!t.failed && (MEM_R32(DC_FB) & 0xffffffu) == 0xffffffu, "w with an x term",
               "the sum for w is not the one its matrix asks for");
    }
}

int main(int argc, char **argv) {
    int strip_cache = 1;
    if (argc == 3 && (!strcmp(argv[1], "--2d") || !strcmp(argv[1], "--bench") || !strcmp(argv[1], "--frontend"))) {
        long rounds = strtol(argv[2], NULL, 10);
        if (rounds < 1 || rounds > 100000) {
            fprintf(stderr, "usage: %s --bench|--frontend|--2d ROUNDS (1 to 100000)\n", argv[0]);
            return 2;
        }
        return bench_main((uint32_t)rounds, argv[1]);
    }
    /* The scenes below run with the vertex cache as the arguments set it, never as the caller's
     * environment left it, so each Makefile run covers the leg it names (the third run passes
     * --vertex-cache-disabled); test_ge_vertex_cache sets both modes itself. */
    int vertex_cache = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--strip-cache-disabled") == 0 && strip_cache) strip_cache = 0;
        else if (strcmp(argv[i], "--vertex-cache-disabled") == 0 && vertex_cache) vertex_cache = 0;
        else {
            fprintf(stderr, "usage: %s [--strip-cache-disabled] [--vertex-cache-disabled]\n", argv[0]);
            return 2;
        }
    }
    env_set("SR_GE_STRIP_CACHE_DISABLE", strip_cache ? NULL : "1");
    env_set("SR_GE_VERTEX_CACHE_DISABLE", vertex_cache ? NULL : "1");
    ge_vertex_cache_reload_env();

    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) {
        fprintf(stderr, "ge_cpu_profile_validate_selftest: no guest arena\n");
        return 2;
    }
    g_mem = arena + 0x08000000u;
    test_ge_prim_continue_nothing(1);
    test_vram_mirror_cpu_stores();
    test_ge_zbuf_span_bounds_cache(0);
    test_ge_zbuf_span_bounds_cache(1);
    test_ge_projected_texture();
    test_ge_texture_declared_size();
    test_ge_texture_mip_levels(MIP_ROUTE_PRIM, "sprite");
    test_ge_texture_mip_levels(MIP_ROUTE_STRIP, "triangles");
    test_ge_triangle_filters();
    test_ge_mip_use_trace_routes();
    test_ge_sprite_one_to_one();
    test_ge_sprite_scissor_clamp();
    test_ge_matrix_cursors();
    test_ge_sprite_scissor_clamp();
    test_ge_immediate_mode();
    test_ge_immediate_stream();
    test_ge_wide_fill();
    test_ge_wide_strips();
    test_ge_sprite_transform_corners();
    test_ge_sprite_huge();
    test_ge_wide_rgb_clear();
    test_ge_texcache_counts();
    test_ge_reciprocal();
    test_ge_interpolation_psp();
    test_ge_interpolation_outside();
    test_ge_line_values();
    test_ge_bilinear_psp();
    test_ge_wide_raster_timing();
    test_ge_raster_stride_bounds();
    test_ge_corner_cells();
    test_ge_corner_mesh();
    test_ge_corner_routes();
    test_ge_corner_extra_column();
    test_ge_corner_whole_pixels();
    test_ge_sprite_corner_orders();
    test_ge_texel_borders();
    test_ge_clear_prims();
    test_ge_prim_continue();
    test_ge_prim_continue_nothing(0);
    test_ge_prim_continue_state();
    test_ge_prim_continue_strip(1);
    test_ge_prim_continue_strip(0);
    test_ge_prim_continue_between_pixels();
    test_ge_prim_continue_projected();
    test_ge_prim_continue_tnl();
    test_ge_prim_continue_outside();
    test_ge_long_lines();
    test_ge_aa_lines();
    build_lists();
    expect_api_contract();

    /* Both profiles, every sample, calibration: the fault-injection base. */
    configure("1", "1", "1", "1");
    run_scene("full");
    run_list(LIST_BAD_CLUT, "full");
    GeCpuProfileStats full = snapshot();
    expect_consistent("full", &full);
    expect_full_coverage("full", &full, strip_cache, vertex_cache, 0);
    expect(full.phase[GE_CPU_CLUT_LOAD].calls > full.clut_loads, "full",
           "an unloaded CLUT span still ends its phase");

    /* Profiles latch until a reset: a changed stride does not apply mid-session, and a
     * second pass accumulates onto the first. */
    env_set("SR_GE_PRIM_PROFILE_STRIDE", "5");
    run_scene("accumulated");
    GeCpuProfileStats accumulated = snapshot();
    expect_consistent("accumulated", &accumulated);
    expect(accumulated.primitive_profile_stride == 1u, "accumulated", "stride latched until reset");
    expect(accumulated.primitive_profile_triangle_candidates ==
               2u * full.primitive_profile_triangle_candidates &&
           accumulated.primitive_commands == 2u * full.primitive_commands,
           "accumulated", "second pass accumulates");

    /* A reset clears every counter and sampling ordinal: a fresh identical run reproduces
     * the first snapshot byte for byte. */
    configure("1", "1", "1", "1");
    GeCpuProfileStats cleared = snapshot();
    expect_consistent("reset", &cleared);
    expect(coarse_counters_zero(&cleared) && sparse_counters_zero(&cleared), "reset",
           "reset clears every counter");
    run_scene("reset");
    run_list(LIST_BAD_CLUT, "reset");
    GeCpuProfileStats rerun = snapshot();
    expect(same_profile(&rerun, &full), "reset", "rerun after reset differs");

    /* The GPU backend seam: hooks take every primitive and flush at list end. */
    GeGpuHooks hooks;
    memset(&hooks, 0, sizeof hooks);
    hooks.tri = hook_tri; hooks.sprite = hook_sprite; hooks.line = hook_line;
    hooks.point = hook_point; hooks.flush = hook_flush; hooks.vram_dirty = hook_vram_dirty;
    ge_set_gpu_hooks(&hooks);
    configure("1", "1", "1", "1");
    run_scene("hooked");
    ge_set_gpu_hooks(NULL);
    GeCpuProfileStats hooked = snapshot();
    expect_consistent("hooked", &hooked);
    expect_full_coverage("hooked", &hooked, strip_cache, vertex_cache, 1);
    expect(s_hook_prims > 0 && s_hook_flushes > 0 &&
           hooked.phase[GE_CPU_FLUSH].calls == hooked.flushes, "hooked", "hook traffic");

    /* Sparse defaults: stride 512, no calibration. */
    configure("1", "1", NULL, NULL);
    run_scene("sparse_default");
    GeCpuProfileStats sparse_default = snapshot();
    expect_consistent("sparse_default", &sparse_default);
    expect(sparse_default.primitive_profile_stride == 512u &&
           !sparse_default.primitive_profile_calibration_enabled &&
           sparse_default.primitive_profile_sampled_total.calls == 0 &&
           sparse_default.primitive_profile_empty_control.calls == 0 &&
           sparse_default.primitive_profile_phase[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE].calls <
               sparse_default.primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE],
           "sparse_default", "sparse sampling below eligibility");

    /* One profile at a time: the other's counters stay zero. */
    configure("1", NULL, NULL, NULL);
    run_scene("coarse_only");
    GeCpuProfileStats coarse_only = snapshot();
    expect_consistent("coarse_only", &coarse_only);
    expect(coarse_only.enabled && !coarse_only.primitive_profile_enabled &&
           coarse_only.primitive_commands > 0 && sparse_counters_zero(&coarse_only),
           "coarse_only", "only the coarse profile counts");
    configure(NULL, "1", "1", NULL);
    run_scene("sparse_only");
    GeCpuProfileStats sparse_only = snapshot();
    expect_consistent("sparse_only", &sparse_only);
    expect(!sparse_only.enabled && sparse_only.primitive_profile_enabled &&
           sparse_only.primitive_profile_triangle_candidates > 0 &&
           coarse_counters_zero(&sparse_only), "sparse_only", "only the sparse profile counts");
    configure(NULL, NULL, NULL, NULL);
    env_set("SR_GPU_CPU_PROFILE", "1");
    ge_cpu_profile_reset();
    run_scene("gpu_cpu_switch");
    GeCpuProfileStats gpu_switch = snapshot();
    expect_consistent("gpu_cpu_switch", &gpu_switch);
    expect(gpu_switch.enabled && gpu_switch.primitive_commands == coarse_only.primitive_commands,
           "gpu_cpu_switch", "SR_GPU_CPU_PROFILE enables the coarse profile");

    /* Profiling off: nothing is counted at all. */
    configure(NULL, NULL, NULL, NULL);
    run_scene("disabled");
    GeCpuProfileStats disabled = snapshot();
    expect_consistent("disabled", &disabled);
    expect(!disabled.enabled && !disabled.primitive_profile_enabled &&
           coarse_counters_zero(&disabled) && sparse_counters_zero(&disabled),
           "disabled", "a disabled profile counts nothing");

    /* A list with no draws: zero-sample populations. */
    configure("1", "1", "1", "1");
    run_list(LIST_EMPTY, "empty_list");
    GeCpuProfileStats empty = snapshot();
    expect_consistent("empty_list", &empty);
    expect(empty.phase[GE_CPU_LIST_TOTAL].calls == 1u && empty.commands == 1u &&
           empty.primitive_commands == 0u && sparse_counters_zero(&empty),
           "empty_list", "one END command and no primitives");

    expect_faults("full", &full);
    expect_faults("hooked", &hooked);
    static const Fault coarse_fault = {
        "type_slot_overcount", m_type_slot_overcount, BIT(PRIMITIVE_TYPES) };
    expect_fault("coarse_only", &coarse_only, &coarse_fault);
    static const Fault sparse_fault = {
        "through_candidate_overcount", m_through_candidate_overcount, BIT(TRIANGLE_MODE_SPLIT) };
    expect_fault("sparse_only", &sparse_only, &sparse_fault);

    test_ge_vram_cpu_visibility();
    test_ge_fb_direct_access();
    test_ge_vram_depth_bit13_absolute_xor();
    test_ge_bounding_box_branch();
    test_ge_bounding_box_recordings();
    test_ge_bounding_box_advance();
    test_ge_vram_view_decode();
    test_ge_vram_view_sources();
    test_ge_vertex_cache(strip_cache);
    test_ge_vertex_cache_changes();
    test_ge_vertex_cache_overwrite();
    test_ge_vertex_cache_overwrite_wide();
    {
        /* The capture files go next to this binary, in the build tree. */
        char dir[1024];
        const char *slash = strrchr(argv[0], '/');
        const char *back = strrchr(argv[0], '\\');
        size_t length;
        if (back && (!slash || back > slash)) slash = back;
        length = slash ? (size_t)(slash - argv[0]) : 0u;
        if (length == 0u || length >= sizeof dir) {
            snprintf(dir, sizeof dir, ".");
        } else {
            memcpy(dir, argv[0], length);
            dir[length] = '\0';
        }
        test_ge_vram_capture(dir);
    }
    test_ge_motion_tap();
    test_ge_list_window_skinned(strip_cache);
    test_ge_list_window_depth();
    test_ge_list_window_backend();
    test_vertex_vram_reads();
    test_ge_vertex_cache_benchmark();
    test_ge_zbuf_installed_span();
    test_ge_zbuf_row_runs(0);
    test_ge_zbuf_row_runs(1);
    test_ge_zbuf_near_vram_end();
    test_ge_rgb_only_clear();
    test_ge_rgb_clear_twin();
    test_ge_specular_skip();
    test_ge_material_colours();
    test_ge_specular_recording();
    test_ge_shade_map_recording();
    test_ge_light_recording();
    test_ge_separate_highlight();
    test_ge_highlight_shapes();
    test_2d(0);
    if (!dc_recordings()) s_failures++;
    if (!tr_recordings()) s_failures++;
    test_w_with_an_x_term();

    printf("ge_cpu_profile_validate_selftest: strip_cache=%s vertex_cache=%s scenarios=%u faults=%u "
           "failures=%d\n", strip_cache ? "on" : "off", vertex_cache ? "on" : "off", s_scenarios,
           s_faults, s_failures);
    free(arena);
    return s_failures ? 1 : 0;
}
