// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 the Nakagawa Recomp authors

#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

//
// ge-time-model-selftest: the GE time model of src/rt/ge.c (SR_GE_TIMING=1, issues #1296 and #6092) against a PSP.
//
// Every published cell of PSP-GE-TIME-001 to -005 and of the cost tables of PSP-GE-TIMING-001 (docs/HARDWARE_ORACLE.md,
// and the comment of 29 December 2026 on issue #6092 with its corrections of 1 January 2027) is a case here. Its
// display lists are built as the probe builds them (tests/fixtures/psp_oracle/probe_ge_sample.c, gt2_*, and probe.c,
// gt_*) and run through ge_run_list() on the production GE object. Its cost is taken as the probe takes it: a list
// with four times the work less a list with the work once, divided by the units more. A table prints the PSP's
// number, the model's before these measurements (commit f3048de3b960) and now, and both ratios.
//
//   table     every cell is within its group's tolerance of the PSP. The tolerance is the largest difference between
//             two boots of the PSP that was published for that group, plus half a unit of the cell's last digit.
//             The model's constants are fitted to these very cells: the table shows that one model holds all of
//             them, not that it is right between them.
//   large     what a list costs grows with its work past 32 bits, and by the same amount each time: nothing wraps.
//   off       with the model off a list costs its command words alone and draws the same bytes.
//   backend   a list costs the same whether ge.c draws it or a GPU backend takes it.
//   cache     a second draw of a texture that fits the cache is cheaper until a TEXFLUSH, also in the next list.
//   clip      what lies outside the scissor, or is culled, costs its vertices alone, and a far corner or one that is
//             no number costs no more than the screen.
//
// --values prints each cell's name and the model's number alone; run on an older ge.c it gives the "before" column.
// No game input.

#include "recomp.h"
#include "debug.h"
#include "ge_capture.h"
#include "ge_shared.h"

#include <inttypes.h>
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
    fprintf(stderr, "ge_time_model_selftest: unexpected runtime call %s addr=0x%08" PRIx32 "\n", what, addr);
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
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)width; (void)value; (void)pc;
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

static uint64_t s_clock_ns = 1000000u;
uint64_t SDL_GetTicksNS(void) {
    s_clock_ns += 7u;
    return s_clock_ns;
}

static int s_fail;

static void check(int ok, const char *cell, const char *what) {
    if (ok) {
        printf("ge time model selftest: PASS %-8s %s\n", cell, what);
    } else {
        fprintf(stderr, "ge time model selftest: FAIL %-8s %s\n", cell, what);
        s_fail++;
    }
}

/* ---- The probe's lists ---- */

#define LIST  0x08100000u
#define VERTS 0x08400000u
#define INDEX 0x08500000u
#define CLUT  0x08510000u
#define TEX   0x08600000u   /* 1 MiB, 64 bytes aligned as the probe's */
#define FB    0x00100000u   /* in VRAM, 512 pixels a row */
#define ZB    0x00190000u
#define FB_W  480u
#define BATCH 768u          /* vertices a PRIM of the ge-time cases */

static uint32_t s_pc;

static void w(uint32_t cmd, uint32_t data) {
    const uint32_t word = (cmd << 24) | (data & 0xFFFFFFu);
    memcpy(SR_HOST(s_pc), &word, 4);
    s_pc += 4;
}
static void wf(uint32_t cmd, float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    w(cmd, bits >> 8);
}
static void w_addr(uint32_t cmd, uint32_t cmd_high, uint32_t at, uint32_t low) {
    w(cmd, at);
    w(cmd_high, (at >> 8 & 0x000F0000u) | low);
}

/* The state every list starts with: 8888 target, everything per pixel off, identity transform with x and y in
 * -1..1 over the screen of `rows` rows. */
static void begin(uint32_t rows) {
    static const uint8_t zero[] = { 0x13, 0x15, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23,
                                    0x24, 0x25, 0x27, 0x28, 0x51, 0x53, 0x54, 0xc0, 0xc2, 0xc6, 0xc7, 0xc8, 0xcd, 0xcf, 0xd3,
                                    0xd4, 0xd6, 0xe8, 0xe9 };
    s_pc = LIST;
    for (size_t i = 0; i < sizeof zero; i++) w(zero[i], 0);
    w(0x9c, FB); w(0x9d, 512); w(0xd2, 3); w(0x9e, ZB); w(0x9f, 512);
    w(0x16, (FB_W - 1u) | (rows - 1u) << 10); w(0xd5, (FB_W - 1u) | (rows - 1u) << 10);
    w(0xd7, 0xFFFF); w(0x50, 1); w(0xe7, 1); w(0xdb, 0x00FF01); w(0xde, 1); w(0xe6, 3); w(0xdf, 0x32);
    w(0xc9, 3); wf(0x48, 1.0f); wf(0x49, 1.0f);
    for (uint32_t m = 0; m < 3u; m++) {
        w(0x3a + 2u * m, 0);
        for (uint32_t i = 0; i < (m == 2u ? 16u : 12u); i++) wf(0x3b + 2u * m, i % (m == 2u ? 5u : 4u) == 0u ? 1.0f : 0.0f);
    }
    wf(0x42, (float)FB_W / 2.0f); wf(0x43, -(float)rows / 2.0f);
    wf(0x45, 2048.0f); wf(0x46, 2048.0f); wf(0x47, 32768.0f);
    w(0x4c, (2048u - FB_W / 2u) << 4); w(0x4d, (2048u - rows / 2u) << 4);
}

static double finish(void) {
    w(0x0f, 0);
    w(0x0c, 0);
    ge_run_list(LIST, 0);
    return ge_timing_run_clk();
}

#define THROUGH 0x00800000u
#define P8 0x080u
#define P16 0x100u
#define PF 0x180u
#define C565 0x010u
#define C5551 0x014u
#define C4444 0x018u
#define C8888 0x01cu
#define T8 0x001u
#define T16 0x002u
#define TF 0x003u
#define N8 0x020u
#define N16 0x040u
#define NF 0x060u
#define WT(fmt, n) ((uint32_t)(fmt) << 9 | ((uint32_t)(n) - 1u) << 14)
#define IX(fmt) ((uint32_t)(fmt) << 11)
#define MORPH(n) (((uint32_t)(n) - 1u) << 18)

static uint32_t fmt_size(uint32_t fmt) { return fmt == 3u ? 4u : fmt; }

/* One attribute: a float, or a signed 16- or 8-bit fraction (or a whole number in through mode). */
static void put(uint8_t *p, uint32_t fmt, float v, int whole) {
    if (fmt == 3u) {
        memcpy(p, &v, 4);
    } else if (fmt == 2u) {
        const int16_t q = (int16_t)(whole ? v : v * 32767.0f);
        memcpy(p, &q, 2);
    } else if (fmt == 1u) {
        *(int8_t *)p = (int8_t)(v * 127.0f);
    }
}

/* Vertex `i` of a cell: x, y, u, v. */
typedef void (*At)(const uint32_t *a, uint32_t i, float p[4]);

static void pack(uint32_t vtype, At at, const uint32_t *a, uint32_t count) {
    const uint32_t tf = vtype & 3u, cf = vtype >> 2 & 7u, nf = vtype >> 5 & 3u, pf = vtype >> 7 & 3u, wf_ = vtype >> 9 & 3u;
    const uint32_t nw = wf_ ? (vtype >> 14 & 7u) + 1u : 0u, morph = (vtype >> 18 & 7u) + 1u, through = vtype >> 23 & 1u;
    const uint32_t size[5] = { fmt_size(wf_), fmt_size(tf), cf == 7u ? 4u : cf ? 2u : 0u, fmt_size(nf), fmt_size(pf) };
    const uint32_t num[5] = { nw, 2u, 1u, 3u, 3u };
    uint32_t off[5], end = 0, align = 1;
    for (uint32_t i = 0; i < 5u; i++) {
        if (size[i]) end = (end + size[i] - 1u) & ~(size[i] - 1u);
        off[i] = end;
        end += size[i] * num[i];
        if (size[i] > align) align = size[i];
    }
    const uint32_t one = (end + align - 1u) & ~(align - 1u);
    uint8_t *out = SR_HOST(VERTS);
    memset(out, 0, (size_t)one * morph * count);
    for (uint32_t i = 0; i < count * morph; i++) {
        uint8_t *v = out + (size_t)i * one;
        float p[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        at(a, i / morph, p);
        for (uint32_t k = 0; k < nw; k++) put(v + off[0] + k * size[0], wf_, 1.0f / (float)nw, 0);
        if (cf) memset(v + off[2], 0xFF, size[2]);
        if (nf) put(v + off[3] + 2u * size[3], nf, 1.0f, 0);
        for (uint32_t k = 0; k < 2u; k++) {
            put(v + off[4] + k * size[4], pf, p[k], (int)through);
            put(v + off[1] + k * size[1], tf, p[2u + k], (int)through);
        }
    }
}

static void prims(uint32_t type, uint32_t vtype, uint32_t count, uint32_t passes) {
    w(0x12, vtype);
    for (uint32_t i = 0; i < passes; i++) {
        w(0x10, VERTS >> 8 & 0x000F0000u);
        w(0x01, VERTS);
        if (vtype >> 11 & 3u) w(0x02, INDEX);
        w(0x04, type << 16 | count);
    }
}

/* Sprites of a[0] x a[1] side by side and row under row; a[2]: texels a pixel, times 16. */
static void at_tile(const uint32_t *a, uint32_t i, float p[4]) {
    const uint32_t cols = FB_W / a[0], k = i / 2u, x = (k % cols + (i & 1u)) * a[0], y = (k / cols + (i & 1u)) * a[1];
    p[0] = (float)x; p[1] = (float)y;
    p[2] = (float)(x * a[2] / 16u); p[3] = (float)(y * a[2] / 16u);
}
static uint32_t tile_vertices(const uint32_t *a) {
    const uint32_t n = 2u * (FB_W / a[0]) * (256u / a[1]);
    return n < BATCH ? n : BATCH;
}

/* Any three vertices in a row span a triangle of about two pixels. a[1]: 1 in through mode. */
static void at_tiny(const uint32_t *a, uint32_t i, float p[4]) {
    const float d = a[1] ? 2.0f : 2.0f / 127.0f;
    p[0] = (i & 1u) ? d : 0.0f;
    p[1] = (i >> 1 & 1u) ? d : 0.0f;
    if (a[1]) { p[0] += 240.0f; p[1] += 128.0f; }
}

/* Each builder adds `passes` passes of a cell's work after begin() and returns its units. */
typedef double (*Build)(const uint32_t *a, uint32_t passes);

/* a[0] vertex type, a[1] 0, a[2] lights plus 1 (0: lighting off), a[3] their type word, a[4] indices: 0 rising, 1 every
 * vertex once in 255, 2 three vertices over and over, a[5] primitive. Unit: a vertex. */
static double b_vertices(const uint32_t *a, uint32_t passes) {
    const uint32_t vtype = a[0], idx = vtype >> 11 & 3u;
    pack(vtype, at_tiny, a, BATCH);
    for (uint32_t i = 0; i < BATCH && idx; i++) {
        const uint32_t v = a[4] == 0u ? i : a[4] == 1u ? i % 255u : i % 3u, bytes = fmt_size(idx);
        memcpy(SR_HOST(INDEX + i * bytes), &v, bytes);
    }
    if (vtype >> 9 & 3u) {
        w(0x2a, 0);
        for (uint32_t i = 0; i < 96u; i++) wf(0x2b, i % 12u % 4u == 0u ? 1.0f : 0.0f);
    }
    for (uint32_t i = 0; i < 8u; i++) wf(0x2c + i, 1.0f / (float)((vtype >> 18 & 7u) + 1u));
    if (a[2]) {
        w(0x17, 1);
        for (uint32_t l = 0; l < 4u; l++) {
            w(0x18 + l, l + 1u < a[2]);
            w(0x5f + l, a[3]);
            for (uint32_t i = 0; i < 3u; i++) {
                wf(0x63 + 3u * l + i, i == 2u ? 1.0f : 0.25f);
                wf(0x6f + 3u * l + i, i == 2u ? -1.0f : 0.0f);
                wf(0x7b + 3u * l + i, i == 0u ? 1.0f : 0.1f);
                w(0x8f + 3u * l + i, 0x404040);
            }
            wf(0x87 + l, 2.0f); wf(0x8b + l, 0.5f);
        }
    }
    prims(a[5], vtype, BATCH, passes);
    return (double)BATCH * passes;
}

/* a[0] 1 for a spline, a[1], a[2] control points, a[3] division, a[4] vertex type: 30 x 16 pixels. Unit: a patch. */
static void at_patch(const uint32_t *a, uint32_t i, float p[4]) {
    p[0] = (float)(i % a[1]) / (float)(a[1] - 1u) * 0.125f;
    p[1] = (float)(i / a[1]) / (float)(a[2] - 1u) * 0.125f;
}
static double b_patches(const uint32_t *a, uint32_t passes) {
    pack(a[4], at_patch, a, a[1] * a[2]);
    w(0x36, a[3] | a[3] << 8); w(0x37, 0); w(0x38, 0); w(0x12, a[4]);
    for (uint32_t i = 0; i < passes; i++) {
        w(0x10, VERTS >> 8 & 0x000F0000u);
        w(0x01, VERTS);
        w(a[0] ? 0x06 : 0x05, a[1] | a[2] << 8 | (a[0] ? 0x0F0000u : 0u));
    }
    return (double)passes;
}

/* a[0] vertex type, a[1] 1, a[2] primitive, a[3] 1 for a strip or fan. Unit: a vertex, of a strip or fan a triangle. */
static double b_tinies(const uint32_t *a, uint32_t passes) {
    pack(a[0], at_tiny, a, BATCH);
    prims(a[2], a[0], BATCH, passes);
    return (double)passes * (a[3] ? BATCH - 2u : BATCH);
}

/* a[0], a[1] a line's dx and dy, a[2] 1 for a strip there and back. Unit: a line. */
static void at_line(const uint32_t *a, uint32_t i, float p[4]) {
    const uint32_t k = a[2] ? 0u : i / 2u;
    p[0] = (float)(k % 8u * 4u + (i & 1u ? a[0] : 0u));
    p[1] = (float)(k / 8u % 32u * 2u + (i & 1u ? a[1] : 0u));
}
static double b_lines(const uint32_t *a, uint32_t passes) {
    pack(THROUGH | P16 | C8888, at_line, a, 128u);
    prims(a[2] ? 2u : 1u, THROUGH | P16 | C8888, 128u, passes);
    return (double)passes * (a[2] ? 127u : 64u);
}

/* a[0], a[1] a tile's width and height, a[3] 1 for two triangles instead of a sprite. Unit: a pixel. */
static void at_quad(const uint32_t *a, uint32_t i, float p[4]) {
    static const uint8_t corner[6] = { 0, 1, 2, 2, 1, 3 };
    const uint32_t cols = FB_W / a[0], k = i / 6u, c = corner[i % 6u];
    p[0] = (float)((k % cols + (c & 1u)) * a[0]);
    p[1] = (float)((k / cols + (c >> 1)) * a[1]);
}
static double b_spans(const uint32_t *a, uint32_t passes) {
    const uint32_t tiles = tile_vertices(a) / 2u;
    const uint32_t use = a[3] && tiles > BATCH / 6u ? BATCH / 6u : tiles, count = use * (a[3] ? 6u : 2u);
    pack(THROUGH | P16 | C8888, a[3] ? at_quad : at_tile, a, count);
    prims(a[3] ? 3u : 6u, THROUGH | P16 | C8888, count, passes);
    return (double)passes * use * a[0] * a[1];
}

/* a[0], a[1] the tile, a[3] pixel format, a[4] to a[7] state words. Unit: a row, or a pixel (b_states). */
static double b_rows(const uint32_t *a, uint32_t passes) {
    const uint32_t count = tile_vertices(a);
    pack(THROUGH | P16 | C8888, at_tile, a, count);
    w(0xd2, a[3]);
    for (uint32_t i = 4; i < 8u; i++) if (a[i]) w(a[i] >> 24, a[i]);
    prims(6u, THROUGH | P16 | C8888, count, passes);
    return (double)passes * count / 2u * a[1];
}
static double b_states(const uint32_t *a, uint32_t passes) { return b_rows(a, passes) * a[0]; }

/* Bind a texture: format, log2 of its sides, swizzle, filter word. */
static void texture(uint32_t fmt, uint32_t lw, uint32_t lh, uint32_t swizzle, uint32_t filter) {
    const uint32_t width = 1u << lw;
    w(0x1e, 1); w(0xc2, swizzle); w(0xc3, fmt);
    w_addr(0xa0, 0xa8, TEX, width < 32u ? 32u : width);
    w(0xb8, lh << 8 | lw); w(0xc6, filter);
    if (fmt >= 4u && fmt <= 7u) {
        w_addr(0xb0, 0xb1, CLUT, 0u);
        w(0xc5, 0x00FF03); w(0xc4, fmt == 4u ? 2u : 32u);
    }
    w(0xcb, 0);
}

/* a[0], a[1] the tiles, a[2] texels a pixel times 16, a[3] format, a[4], a[5] log2 of the sides, a[6] swizzle, a[7]
 * filter. Unit: a pixel. */
static double b_textured(const uint32_t *a, uint32_t passes) {
    const uint32_t count = tile_vertices(a);
    pack(THROUGH | P16 | T16, at_tile, a, count);
    texture(a[3], a[4], a[5], a[6], a[7]);
    prims(6u, THROUGH | P16 | T16, count, passes);
    return (double)passes * count / 2u * a[0] * a[1];
}

/* a[0] palette format, a[1] blocks of 32 bytes. Unit: a load. With a[2] the address is written before each load, as
 * sceGuClutLoad does, and the unit is a 32-bit entry. */
static double b_palettes(const uint32_t *a, uint32_t passes) {
    w_addr(0xb0, 0xb1, CLUT, 0u);
    w(0xc5, 0xFF00u | a[0]);
    for (uint32_t i = 0; i < 64u * passes; i++) {
        if (a[2]) w_addr(0xb0, 0xb1, CLUT, 0u);
        w(0xc4, a[1]);
    }
    return 64.0 * passes * (a[2] ? 8u * a[1] : 1u);
}

/* A sprite of 16 x 16 pixels each, with before it: a[0] 0 nothing, 1 TEXFLUSH, 2 another texture address and TEXFLUSH.
 * a[1] format. Unit: a sprite. */
static double b_switches(const uint32_t *a, uint32_t passes) {
    static const uint32_t tile[3] = { 16u, 16u, 16u };
    pack(THROUGH | P16 | T16, at_tile, tile, 256u);
    texture(a[1], 6u, 6u, 0u, 0u);
    w(0x12, THROUGH | P16 | T16); w(0x10, VERTS >> 8 & 0x000F0000u); w(0x01, VERTS);
    for (uint32_t i = 0; i < 128u * passes; i++) {
        if (i % 128u == 0u) w(0x01, VERTS);
        if (a[0] == 2u) w(0xa0, TEX + (i & 15u) * 0x4000u);
        if (a[0]) w(0xcb, 0);
        w(0x04, 6u << 16 | 2u);
    }
    return 128.0 * passes;
}

/* ge-timing (probe.c). Seven strips of 64 pixels and one of 32, 272 rows high, over the screen. */
static void at_strip(const uint32_t *a, uint32_t i, float p[4]) {
    const uint32_t k = i / 2u, x = (i & 1u) ? (k == 7u ? FB_W : (k + 1u) * 64u) : k * 64u, y = (i & 1u) ? 272u : 0u;
    (void)a;
    p[0] = (float)x; p[1] = (float)y; p[2] = (float)x; p[3] = (float)y;
}
static void at_strip_xf(const uint32_t *a, uint32_t i, float p[4]) {
    at_strip(a, i, p);
    p[0] = p[0] / 240.0f - 1.0f; p[1] = 1.0f - p[1] / 136.0f;
}
/* a[0] to a[3] state words, a[4] 1 in transform mode, a[5] 1: the first word is a clear around each pass. Unit: a pixel. */
static double b_strips(const uint32_t *a, uint32_t passes) {
    const uint32_t vtype = a[4] ? PF | C8888 : THROUGH | P16 | C8888;
    pack(vtype, a[4] ? at_strip_xf : at_strip, a, 16u);
    for (uint32_t i = a[5]; i < 4u; i++) if (a[i]) w(a[i] >> 24, a[i]);
    for (uint32_t i = 0; i < passes; i++) {
        if (a[5]) w(0xd3, a[0]);
        prims(6u, vtype, 16u, 1u);
        if (a[5]) w(0xd3, 0);
    }
    return 480.0 * 272.0 * passes;
}
/* a[3] format, a[4] log2 of both sides, a[6] swizzle, a[7] filter. Unit: a pixel. */
static double b_strips_textured(const uint32_t *a, uint32_t passes) {
    pack(THROUGH | P16 | T16, at_strip, a, 16u);
    texture(a[3], a[4], a[4], a[6], a[7]);
    prims(6u, THROUGH | P16 | T16, 16u, passes);
    return 480.0 * 272.0 * passes;
}
/* a[0] 0: NOP, 1 four material words in turn, 2 a matrix of twelve words and its select word. Unit: a word. */
static double b_words(const uint32_t *a, uint32_t passes) {
    static const uint8_t state[4] = { 0x55, 0x56, 0x57, 0x5c };
    const uint32_t n = 1024u * passes / 13u * 13u;
    for (uint32_t i = 0; i < n; i++) {
        if (a[0] == 0u) w(0, 0);
        else if (a[0] == 1u) w(state[i & 3u], 0x808080);
        else if (i % 13u == 0u) w(0x3a, 0);
        else wf(0x3b, (i % 13u - 1u) % 4u == 0u ? 1.0f : 0.0f);
    }
    return (double)n;
}
/* One-pixel triangles in through mode. a[0] 1: a PRIM each. Unit: a triangle. */
static void at_pixel(const uint32_t *a, uint32_t i, float p[4]) {
    (void)a;
    p[0] = 240.0f + (float)(i % 3u == 1u);
    p[1] = 136.0f + (float)(i % 3u == 2u);
}
static double b_pixel_triangles(const uint32_t *a, uint32_t passes) {
    pack(THROUGH | P16 | C8888, at_pixel, a, 1024u * 3u);
    if (!a[0]) {
        prims(3u, THROUGH | P16 | C8888, 1024u * 3u, passes);
    } else {
        for (uint32_t i = 0; i < 1024u * passes; i++) prims(3u, THROUGH | P16 | C8888, 3u, 1u);
    }
    return 1024.0 * passes;
}
/* A copy of 256 x 256 texels of 32 bits into VRAM, a[0] 1: from VRAM. Unit: a byte. */
static double b_transfers(const uint32_t *a, uint32_t passes) {
    const uint32_t src = a[0] ? 0x04000000u : TEX, dst = 0x04100000u;
    w(0xb2, src & 0xFFFFF0u); w(0xb3, (src >> 8 & 0xFF0000u) | 512u);
    w(0xb4, dst & 0xFFFFF0u); w(0xb5, (dst >> 8 & 0xFF0000u) | 512u);
    w(0xeb, 0); w(0xec, 0); w(0xee, 255u | 255u << 10);
    for (uint32_t i = 0; i < passes; i++) w(0xea, 1);
    return 262144.0 * passes;
}
/* s1: 256 x 256 pixels in sprites of a[0] x 256. Unit: a pixel, and the whole list counts. */
static void at_square(const uint32_t *a, uint32_t i, float p[4]) {
    p[0] = (float)((i / 2u + (i & 1u)) * a[0]);
    p[1] = (i & 1u) ? 256.0f : 0.0f;
}
static double b_square(const uint32_t *a, uint32_t passes) {
    pack(THROUGH | P16 | C8888, at_square, a, 512u / a[0]);
    prims(6u, THROUGH | P16 | C8888, 512u / a[0], passes);
    return 65536.0 * passes;
}

/* ---- A GPU backend stand-in that takes every primitive and draws nothing ---- */

static unsigned long s_taken;
static int take_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) { (void)a; (void)b; (void)c; (void)persp; s_taken++; return 1; }
static int take_sprite(const GeVtx *a, const GeVtx *b, int persp) { (void)a; (void)b; (void)persp; s_taken++; return 1; }
static int take_line(const GeVtx *a, const GeVtx *b, int persp) { (void)a; (void)b; (void)persp; s_taken++; return 1; }
static int take_point(const GeVtx *a, int persp) { (void)a; (void)persp; s_taken++; return 1; }
static const GeGpuHooks s_taker = { .tri = take_tri, .sprite = take_sprite, .line = take_line, .point = take_point };

/* ---- The published numbers ---- */

enum { G_VERTEX, G_PATCH, G_SMALL, G_TILE, G_LINE, G_ROW, G_STATE, G_TEX, G_PAL, G_SWITCH, G_T, G_T_TEX, G_COUNT };

/* `spread`: the largest difference between two boots that was published for the group. */
static const struct { const char *title, *spread_of; double spread; } s_group[G_COUNT] = {
    [G_VERTEX] = { "PSP-GE-TIME-001, 2026-12-28: a vertex", "vertex and patch cells of two boots (issue #6092, 2027-01-01)", 0.040 },
    [G_PATCH]  = { "PSP-GE-TIME-001, 2026-12-28: a patch of 30 x 16 pixels", "vertex and patch cells of two boots", 0.040 },
    [G_SMALL]  = { "PSP-GE-TIME-002, 2026-12-28: a vertex of a small primitive, through mode", "boots 448 and 472", 0.041 },
    [G_TILE]   = { "PSP-GE-TIME-002, 2026-12-28: a pixel of a tile", "boots 448 and 472", 0.041 },
    [G_LINE]   = { "PSP-GE-TIME-002, 2026-12-28: a line", "boots 448 and 472", 0.041 },
    [G_ROW]    = { "PSP-GE-TIME-004, 2026-12-28: a row of a sprite", "boots 448 and 476", 0.018 },
    [G_STATE]  = { "PSP-GE-TIME-004, 2026-12-28: a pixel of a 60 x 256 sprite by state", "boots 448 and 476", 0.018 },
    [G_TEX]    = { "PSP-GE-TIME-003, 2026-12-28: a pixel of a textured 60 x 256 sprite", "boots 448 and 474", 0.068 },
    [G_PAL]    = { "PSP-GE-TIME-005, 2026-12-28: a palette load", "one boot only: its two formats, to the last digit", 0.004 },
    [G_SWITCH] = { "PSP-GE-TIME-005, 2026-12-28: a textured 16 x 16 sprite", "one boot only: the textures of boots 448 and 474", 0.068 },
    [G_T]      = { "PSP-GE-TIMING-001, 2026-10-27: the other cells", "boots 46 and 464, the 13 cells in both", 0.035 },
    [G_T_TEX]  = { "PSP-GE-TIMING-001, 2026-10-27: a pixel of textured 64 x 272 strips", "the textures of boots 448 and 474", 0.068 },
};

typedef struct {
    int group;
    const char *name;
    const char *psp;       /* as published: its last digit counts */
    double before;         /* the model at commit f3048de3b960 */
    Build build;
    uint32_t passes;
    uint32_t a[8];
} Cell;

#define PLAIN 0u
#define LIT(n) ((n) + 1u)

static const Cell s_cells[] = {
    { G_VERTEX, "c-pos32", "6.21", 6.18345, b_vertices, 6u, { PF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-pos16", "5.06", 5.08345, b_vertices, 6u, { P16, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-pos8", "9.46", 9.48345, b_vertices, 6u, { P8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-strip", "6.30", 6.18345, b_vertices, 6u, { PF, 0u, PLAIN, 0u, 0u, 4u } },
    { G_VERTEX, "fan", "6.21", 6.18345, b_vertices, 6u, { PF, 0u, PLAIN, 0u, 0u, 5u } },
    { G_VERTEX, "i16", "38.9", 38.9861, b_vertices, 6u, { PF | IX(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "i16-255", "39.0", 38.9861, b_vertices, 6u, { PF | IX(2), 0u, PLAIN, 0u, 1u, 3u } },
    { G_VERTEX, "i16-same", "38.6", 38.9861, b_vertices, 6u, { PF | IX(2), 0u, PLAIN, 0u, 2u, 3u } },
    { G_VERTEX, "i16-strip", "38.4", 38.9861, b_vertices, 6u, { PF | IX(2), 0u, PLAIN, 0u, 0u, 4u } },
    { G_VERTEX, "i8-255", "37.4", 38.9861, b_vertices, 6u, { PF | IX(1), 0u, PLAIN, 0u, 1u, 3u } },
    { G_VERTEX, "i8-same", "37.1", 38.9861, b_vertices, 6u, { PF | IX(1), 0u, PLAIN, 0u, 2u, 3u } },
    { G_VERTEX, "i32", "41.3", 38.9861, b_vertices, 6u, { PF | IX(3), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "i16-pos16", "36.4", 38.9861, b_vertices, 6u, { P16 | IX(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "i16-pos8", "35.0", 38.9861, b_vertices, 6u, { P8 | IX(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "i8-pos16", "34.6", 38.9861, b_vertices, 6u, { P16 | IX(1), 0u, PLAIN, 0u, 1u, 3u } },
    { G_VERTEX, "i8-pos8", "33.8", 38.9861, b_vertices, 6u, { P8 | IX(1), 0u, PLAIN, 0u, 1u, 3u } },
    { G_VERTEX, "p16-all16-i16", "39.8", 51.1361, b_vertices, 6u, { P16 | T16 | C565 | N8 | IX(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-col8888", "8.20", 8.18345, b_vertices, 6u, { PF | C8888, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "col565", "8.19", 8.18345, b_vertices, 6u, { PF | C565, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "col5551", "8.33", 8.18345, b_vertices, 6u, { PF | C5551, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "col4444", "8.20", 8.18345, b_vertices, 6u, { PF | C4444, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-uv32", "10.24", 10.2335, b_vertices, 6u, { PF | TF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "uv16", "8.31", 10.2335, b_vertices, 6u, { PF | T16, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "uv8", "8.3", 10.2335, b_vertices, 6u, { PF | T8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-nrm32", "12.51", 12.2835, b_vertices, 6u, { PF | NF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "nrm16", "10.2", 12.2835, b_vertices, 6u, { PF | N16, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "nrm8", "8.25", 12.2835, b_vertices, 6u, { PF | N8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p16-c565", "5.20", 7.08345, b_vertices, 6u, { P16 | C565, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p16-uv16", "5.86", 9.13345, b_vertices, 6u, { P16 | T16, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p16-n8", "5.86", 11.1835, b_vertices, 6u, { P16 | N8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p8-uv8", "5.05", 13.5335, b_vertices, 6u, { P8 | T8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p16-uv16-c565", "6.17", 11.1335, b_vertices, 6u, { P16 | T16 | C565, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p16-uv16-n8", "7.24", 15.2335, b_vertices, 6u, { P16 | T16 | N8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "p16-uv8-n8", "6.42", 15.2335, b_vertices, 6u, { P16 | T8 | N8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "pf-uvf-c8888", "12.06", 12.2335, b_vertices, 6u, { PF | TF | C8888, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "pf-uvf-nf", "16.39", 16.3335, b_vertices, 6u, { PF | TF | NF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-w32-1", "10.72", 16.7835, b_vertices, 6u, { PF | WT(3, 1), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w16-1", "10.7", 16.7835, b_vertices, 6u, { PF | WT(2, 1), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w8-1", "10.7", 16.7835, b_vertices, 6u, { PF | WT(1, 1), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w32-2", "17.58", 23.7835, b_vertices, 6u, { PF | WT(3, 2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w32-3", "24.31", 30.7835, b_vertices, 6u, { PF | WT(3, 3), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-w32-4", "31.30", 37.7835, b_vertices, 6u, { PF | WT(3, 4), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w16-4", "31.2", 37.7835, b_vertices, 6u, { PF | WT(2, 4), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w8-4", "31.2", 37.7835, b_vertices, 6u, { PF | WT(1, 4), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w16-8", "59.43", 65.7835, b_vertices, 6u, { PF | WT(2, 8), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w8-8", "59.4", 65.7835, b_vertices, 6u, { PF | WT(1, 8), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w8-4-p16-n8", "43.30", 42.7835, b_vertices, 6u, { P16 | N8 | WT(1, 4), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "w8-8-p16-n8-uv16", "83.58", 74.8335, b_vertices, 6u, { P16 | N8 | T16 | WT(1, 8), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "c-lights0", "12.51", 12.2835, b_vertices, 6u, { PF | NF, 0u, LIT(0u), 0u, 0u, 3u } },
    { G_VERTEX, "c-lights1", "12.24", 12.2835, b_vertices, 6u, { PF | NF, 0u, LIT(1u), 0u, 0u, 3u } },
    { G_VERTEX, "lights2", "12.34", 12.2835, b_vertices, 6u, { PF | NF, 0u, LIT(2u), 0u, 0u, 3u } },
    { G_VERTEX, "lights3", "12.82", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(3u), 0u, 0u, 3u } },
    { G_VERTEX, "c-lights4", "13.43", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(4u), 0u, 0u, 3u } },
    { G_VERTEX, "dir-spec1", "12.37", 12.2835, b_vertices, 6u, { PF | NF, 0u, LIT(1u), 1u, 0u, 3u } },
    { G_VERTEX, "dir-spec4", "16.61", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(4u), 1u, 0u, 3u } },
    { G_VERTEX, "dir-pow4", "13.14", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(4u), 2u, 0u, 3u } },
    { G_VERTEX, "point1", "22.22", 12.2835, b_vertices, 6u, { PF | NF, 0u, LIT(1u), 0x100u, 0u, 3u } },
    { G_VERTEX, "point4", "55.32", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(4u), 0x100u, 0u, 3u } },
    { G_VERTEX, "spot1", "22.21", 12.2835, b_vertices, 6u, { PF | NF, 0u, LIT(1u), 0x200u, 0u, 3u } },
    { G_VERTEX, "spot4", "55.36", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(4u), 0x200u, 0u, 3u } },
    { G_VERTEX, "spot-spec4", "87.53", 13.4835, b_vertices, 6u, { PF | NF, 0u, LIT(4u), 0x201u, 0u, 3u } },
    { G_VERTEX, "morph2", "12.56", 6.18345, b_vertices, 6u, { PF | MORPH(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "morph4", "24.59", 6.18345, b_vertices, 6u, { PF | MORPH(4), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "morph8", "49.39", 6.18345, b_vertices, 6u, { PF | MORPH(8), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "morph2-p16", "7.85", 5.08345, b_vertices, 6u, { P16 | MORPH(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_VERTEX, "morph2-nf", "24.48", 12.2835, b_vertices, 6u, { PF | NF | MORPH(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_PATCH, "bez-4x4-1", "229", 325.21, b_patches, 64u, { 0u, 4u, 4u, 1u, PF } },
    { G_PATCH, "bez-4x4-2", "230", 357.21, b_patches, 64u, { 0u, 4u, 4u, 2u, PF } },
    { G_PATCH, "bez-4x4-4", "319", 413.21, b_patches, 64u, { 0u, 4u, 4u, 4u, PF } },
    { G_PATCH, "bez-4x4-8", "869", 533.21, b_patches, 64u, { 0u, 4u, 4u, 8u, PF } },
    { G_PATCH, "bez-4x4-16", "2869", 773.21, b_patches, 64u, { 0u, 4u, 4u, 16u, PF } },
    { G_PATCH, "bez-7x7-4", "1256", 734.51, b_patches, 64u, { 0u, 7u, 7u, 4u, PF } },
    { G_PATCH, "bez-4x4-4-p16", "308", 403.61, b_patches, 64u, { 0u, 4u, 4u, 4u, P16 } },
    { G_PATCH, "bez-4x4-4-uvc", "482", 510.01, b_patches, 64u, { 0u, 4u, 4u, 4u, PF | TF | C8888 } },
    { G_PATCH, "spl-4x4-4", "332", 413.21, b_patches, 64u, { 1u, 4u, 4u, 4u, PF } },
    { G_PATCH, "spl-4x4-8", "871", 533.21, b_patches, 64u, { 1u, 4u, 4u, 8u, PF } },
    { G_PATCH, "spl-7x7-4", "4875", 878.51, b_patches, 64u, { 1u, 7u, 7u, 4u, PF } },
    { G_SMALL, "c-tri-p16-c8888", "6.24", 6.18345, b_tinies, 6u, { THROUGH | P16 | C8888, 1u, 3u, 0u } },
    { G_SMALL, "tri-p16", "5.07", 6.18345, b_tinies, 6u, { THROUGH | P16, 1u, 3u, 0u } },
    { G_SMALL, "tri-pf", "6.17", 6.18345, b_tinies, 6u, { THROUGH | PF, 1u, 3u, 0u } },
    { G_SMALL, "tri-p16-c565", "5.03", 6.18345, b_tinies, 6u, { THROUGH | P16 | C565, 1u, 3u, 0u } },
    { G_SMALL, "tri-p16-c4444", "5.14", 6.18345, b_tinies, 6u, { THROUGH | P16 | C4444, 1u, 3u, 0u } },
    { G_SMALL, "tri-p16-uv16", "5.95", 6.18345, b_tinies, 6u, { THROUGH | P16 | T16, 1u, 3u, 0u } },
    { G_SMALL, "tri-pf-uvf", "9.90", 6.18345, b_tinies, 6u, { THROUGH | PF | TF, 1u, 3u, 0u } },
    { G_SMALL, "tri-p16-uv16-c8888", "8.21", 6.18345, b_tinies, 6u, { THROUGH | P16 | T16 | C8888, 1u, 3u, 0u } },
    { G_SMALL, "tri-pf-uvf-c8888", "12.29", 6.18345, b_tinies, 6u, { THROUGH | PF | TF | C8888, 1u, 3u, 0u } },
    { G_SMALL, "strip", "6.17", 6.1996, b_tinies, 6u, { THROUGH | P16 | C8888, 1u, 4u, 1u } },
    { G_SMALL, "thru-fan", "6.19", 6.1996, b_tinies, 6u, { THROUGH | P16 | C8888, 1u, 5u, 1u } },
    { G_SMALL, "sprite", "6.11", 6.18345, b_tinies, 6u, { THROUGH | P16 | C8888, 1u, 6u, 0u } },
    { G_SMALL, "sprite-uv16", "5.89", 6.18345, b_tinies, 6u, { THROUGH | P16 | T16, 1u, 6u, 0u } },
    { G_SMALL, "sprite-pf-uvf", "10.41", 6.18345, b_tinies, 6u, { THROUGH | PF | TF, 1u, 6u, 0u } },
    { G_SMALL, "point", "6.20", 6.18345, b_tinies, 6u, { THROUGH | P16 | C8888, 1u, 0u, 0u } },
    { G_SMALL, "point-pf", "8.19", 6.18345, b_tinies, 6u, { THROUGH | PF | C8888, 1u, 0u, 0u } },
    { G_TILE, "spr-2x16", "1.00", 0.779216, b_spans, 8u, { 2u, 16u, 0u, 0u } },
    { G_TILE, "spr-4x16", "0.51", 0.526608, b_spans, 8u, { 4u, 16u, 0u, 0u } },
    { G_TILE, "spr-8x16", "0.38", 0.400304, b_spans, 8u, { 8u, 16u, 0u, 0u } },
    { G_TILE, "spr-8x128", "0.38", 0.399522, b_spans, 2u, { 8u, 128u, 0u, 0u } },
    { G_TILE, "spr-16x16", "0.32", 0.337152, b_spans, 8u, { 16u, 16u, 0u, 0u } },
    { G_TILE, "spr-32x2", "0.41", 0.307858, b_spans, 8u, { 32u, 2u, 0u, 0u } },
    { G_TILE, "spr-32x16", "0.29", 0.305772, b_spans, 2u, { 32u, 16u, 0u, 0u } },
    { G_TILE, "spr-32x128", "0.29", 0.305772, b_spans, 2u, { 32u, 128u, 0u, 0u } },
    { G_TILE, "spr-40x16", "0.70", 0.299522, b_spans, 2u, { 40u, 16u, 0u, 0u } },
    { G_TILE, "spr-48x16", "0.62", 0.520522, b_spans, 2u, { 48u, 16u, 0u, 0u } },
    { G_TILE, "spr-60x16", "0.60", 0.520522, b_spans, 2u, { 60u, 16u, 0u, 0u } },
    { G_TILE, "spr-80x16", "0.58", 0.520522, b_spans, 2u, { 80u, 16u, 0u, 0u } },
    { G_TILE, "spr-160x16", "0.50", 0.520522, b_spans, 2u, { 160u, 16u, 0u, 0u } },
    { G_TILE, "spr-480x4", "0.51", 0.520522, b_spans, 2u, { 480u, 4u, 0u, 0u } },
    { G_TILE, "spr-480x16", "0.50", 0.520522, b_spans, 2u, { 480u, 16u, 0u, 0u } },
    { G_TILE, "spr-480x128", "0.51", 0.520522, b_spans, 2u, { 480u, 128u, 0u, 0u } },
    { G_TILE, "tris-2x16", "1.39", 1.1594, b_spans, 8u, { 2u, 16u, 0u, 1u } },
    { G_TILE, "tris-4x16", "0.78", 0.719323, b_spans, 8u, { 4u, 16u, 0u, 1u } },
    { G_TILE, "tris-8x16", "0.49", 0.512287, b_spans, 8u, { 8u, 16u, 0u, 1u } },
    { G_TILE, "tris-8x128", "0.55", 0.508897, b_spans, 2u, { 8u, 128u, 0u, 1u } },
    { G_TILE, "tris-16x16", "0.35", 0.39705, b_spans, 8u, { 16u, 16u, 0u, 1u } },
    { G_TILE, "tris-32x2", "0.58", 0.579698, b_spans, 8u, { 32u, 2u, 0u, 1u } },
    { G_TILE, "tris-32x16", "0.33", 0.337478, b_spans, 2u, { 32u, 16u, 0u, 1u } },
    { G_TILE, "tris-32x128", "0.33", 0.336045, b_spans, 2u, { 32u, 128u, 0u, 1u } },
    { G_TILE, "tris-40x16", "0.55", 0.324782, b_spans, 2u, { 40u, 16u, 0u, 1u } },
    { G_TILE, "tris-48x16", "0.51", 0.316319, b_spans, 2u, { 48u, 16u, 0u, 1u } },
    { G_TILE, "tris-60x16", "0.60", 0.385142, b_spans, 2u, { 60u, 16u, 0u, 1u } },
    { G_TILE, "tris-80x16", "0.56", 0.448497, b_spans, 2u, { 80u, 16u, 0u, 1u } },
    { G_TILE, "tris-160x16", "0.55", 0.500404, b_spans, 2u, { 160u, 16u, 0u, 1u } },
    { G_TILE, "tris-480x4", "0.53", 0.520522, b_spans, 2u, { 480u, 4u, 0u, 1u } },
    { G_TILE, "tris-480x16", "0.53", 0.517199, b_spans, 2u, { 480u, 16u, 0u, 1u } },
    { G_TILE, "tris-480x128", "0.52", 0.518406, b_spans, 2u, { 480u, 128u, 0u, 1u } },
    { G_LINE, "line-1x0", "13.2", 13.2014, b_lines, 32u, { 1u, 0u, 0u } },
    { G_LINE, "line-8x0", "13.1", 13.2014, b_lines, 32u, { 8u, 0u, 0u } },
    { G_LINE, "line-32x0", "21.3", 13.2014, b_lines, 32u, { 32u, 0u, 0u } },
    { G_LINE, "line-128x0", "71.3", 68.0814, b_lines, 6u, { 128u, 0u, 0u } },
    { G_LINE, "line-400x0", "211.0", 209.521, b_lines, 6u, { 400u, 0u, 0u } },
    { G_LINE, "line-0x8", "16.7", 13.2014, b_lines, 32u, { 0u, 8u, 0u } },
    { G_LINE, "line-0x32", "69.3", 43.0434, b_lines, 32u, { 0u, 32u, 0u } },
    { G_LINE, "line-0x128", "264.1", 165.347, b_lines, 6u, { 0u, 128u, 0u } },
    { G_LINE, "line-8x8", "17.9", 13.2014, b_lines, 32u, { 8u, 8u, 0u } },
    { G_LINE, "line-32x32", "65.7", 43.0434, b_lines, 6u, { 32u, 32u, 0u } },
    { G_LINE, "line-128x128", "254.8", 165.347, b_lines, 6u, { 128u, 128u, 0u } },
    { G_LINE, "line-128x32", "68.9", 70.1694, b_lines, 6u, { 128u, 32u, 0u } },
    { G_LINE, "line-32x128", "260.3", 165.347, b_lines, 6u, { 32u, 128u, 0u } },
    { G_LINE, "lines-8x0", "9.2", 6.65268, b_lines, 32u, { 8u, 0u, 1u } },
    { G_LINE, "lines-128x0", "65.9", 67.5846, b_lines, 6u, { 128u, 0u, 1u } },
    { G_LINE, "lines-32x32", "59.6", 42.5466, b_lines, 6u, { 32u, 32u, 1u } },
    { G_ROW, "w4-8888", "2.0", 2.10643, b_rows, 2u, { 4u, 16u, 0u, 3u } },
    { G_ROW, "w8-8888", "3.0", 3.20243, b_rows, 2u, { 8u, 16u, 0u, 3u } },
    { G_ROW, "w16-8888", "5.1", 5.39443, b_rows, 2u, { 16u, 16u, 0u, 3u } },
    { G_ROW, "w24-8888", "7.1", 7.58852, b_rows, 2u, { 24u, 16u, 0u, 3u } },
    { G_ROW, "w32-8888", "9.1", 9.78469, b_rows, 2u, { 32u, 16u, 0u, 3u } },
    { G_ROW, "w33-8888", "26.9", 10.0599, b_rows, 2u, { 33u, 16u, 0u, 3u } },
    { G_ROW, "w34-8888", "26.8", 10.3339, b_rows, 2u, { 34u, 16u, 0u, 3u } },
    { G_ROW, "w36-8888", "26.9", 10.8833, b_rows, 2u, { 36u, 16u, 0u, 3u } },
    { G_ROW, "w40-8888", "27.9", 11.9809, b_rows, 2u, { 40u, 16u, 0u, 3u } },
    { G_ROW, "w47-8888", "29.8", 13.903, b_rows, 2u, { 47u, 16u, 0u, 3u } },
    { G_ROW, "w48-8888", "29.9", 24.985, b_rows, 2u, { 48u, 16u, 0u, 3u } },
    { G_ROW, "w56-8888", "30.9", 29.1513, b_rows, 2u, { 56u, 16u, 0u, 3u } },
    { G_ROW, "w60-8888", "36.2", 31.2313, b_rows, 2u, { 60u, 16u, 0u, 3u } },
    { G_ROW, "w63-8888", "41.2", 32.7958, b_rows, 2u, { 63u, 16u, 0u, 3u } },
    { G_ROW, "w64-8888", "31.5", 33.3158, b_rows, 2u, { 64u, 16u, 0u, 3u } },
    { G_ROW, "w96-8888", "47.7", 49.9701, b_rows, 2u, { 96u, 16u, 0u, 3u } },
    { G_ROW, "w4-565", "2.0", 1.09043, b_rows, 2u, { 4u, 16u, 0u, 0u } },
    { G_ROW, "w8-565", "3.1", 2.17043, b_rows, 2u, { 8u, 16u, 0u, 0u } },
    { G_ROW, "w16-565", "5.0", 4.33043, b_rows, 2u, { 16u, 16u, 0u, 0u } },
    { G_ROW, "w24-565", "7.1", 6.49252, b_rows, 2u, { 24u, 16u, 0u, 0u } },
    { G_ROW, "w32-565", "9.2", 8.65669, b_rows, 2u, { 32u, 16u, 0u, 0u } },
    { G_ROW, "w33-565", "9.4", 8.92788, b_rows, 2u, { 33u, 16u, 0u, 0u } },
    { G_ROW, "w34-565", "9.7", 9.19788, b_rows, 2u, { 34u, 16u, 0u, 0u } },
    { G_ROW, "w36-565", "10.1", 9.73926, b_rows, 2u, { 36u, 16u, 0u, 0u } },
    { G_ROW, "w40-565", "11.2", 10.8209, b_rows, 2u, { 40u, 16u, 0u, 0u } },
    { G_ROW, "w47-565", "18.8", 12.715, b_rows, 2u, { 47u, 16u, 0u, 0u } },
    { G_ROW, "w48-565", "13.1", 12.985, b_rows, 2u, { 48u, 16u, 0u, 0u } },
    { G_ROW, "w56-565", "21.8", 15.1513, b_rows, 2u, { 56u, 16u, 0u, 0u } },
    { G_ROW, "w60-565", "26.4", 16.2313, b_rows, 2u, { 60u, 16u, 0u, 0u } },
    { G_ROW, "w63-565", "29.5", 17.0458, b_rows, 2u, { 63u, 16u, 0u, 0u } },
    { G_ROW, "w64-565", "17.4", 17.3158, b_rows, 2u, { 64u, 16u, 0u, 0u } },
    { G_ROW, "w96-565", "39.4", 25.9701, b_rows, 2u, { 96u, 16u, 0u, 0u } },
    { G_ROW, "w4-5551", "2.0", 1.09043, b_rows, 2u, { 4u, 16u, 0u, 1u } },
    { G_ROW, "w4-4444", "2.0", 1.09043, b_rows, 2u, { 4u, 16u, 0u, 2u } },
    { G_ROW, "w32-5551", "9.2", 8.65669, b_rows, 2u, { 32u, 16u, 0u, 1u } },
    { G_ROW, "w32-4444", "9.2", 8.65669, b_rows, 2u, { 32u, 16u, 0u, 2u } },
    { G_ROW, "w40-5551", "11.2", 10.8209, b_rows, 2u, { 40u, 16u, 0u, 1u } },
    { G_ROW, "w40-4444", "11.2", 10.8209, b_rows, 2u, { 40u, 16u, 0u, 2u } },
    { G_ROW, "w60-5551", "26.4", 16.2313, b_rows, 2u, { 60u, 16u, 0u, 1u } },
    { G_ROW, "w60-4444", "26.4", 16.2313, b_rows, 2u, { 60u, 16u, 0u, 2u } },
    { G_ROW, "z-w4-8888", "2.1", 3.05043, b_rows, 2u, { 4u, 16u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w8-8888", "3.0", 6.09043, b_rows, 2u, { 8u, 16u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w16-8888", "5.2", 12.1704, b_rows, 2u, { 16u, 16u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w32-8888", "21.5", 24.3367, b_rows, 2u, { 32u, 16u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w48-8888", "39.9", 36.505, b_rows, 2u, { 48u, 16u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w64-8888", "48.8", 48.6758, b_rows, 2u, { 64u, 16u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w4-565", "2.0", 1.13043, b_rows, 2u, { 4u, 16u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w8-565", "3.0", 2.25043, b_rows, 2u, { 8u, 16u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w16-565", "5.1", 4.49043, b_rows, 2u, { 16u, 16u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w32-565", "9.2", 8.97669, b_rows, 2u, { 32u, 16u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w48-565", "13.8", 13.465, b_rows, 2u, { 48u, 16u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "z-w64-565", "17.9", 17.9558, b_rows, 2u, { 64u, 16u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_ROW, "clr-w4-8888", "2.0", 2.10643, b_rows, 2u, { 4u, 16u, 0u, 3u, 0xD3000101u } },
    { G_ROW, "clr-w4-565", "2.0", 1.09043, b_rows, 2u, { 4u, 16u, 0u, 0u, 0xD3000101u } },
    { G_ROW, "clr-w8-8888", "3.0", 3.20243, b_rows, 2u, { 8u, 16u, 0u, 3u, 0xD3000101u } },
    { G_ROW, "clr-w8-565", "3.1", 2.17043, b_rows, 2u, { 8u, 16u, 0u, 0u, 0xD3000101u } },
    { G_ROW, "clr-w16-8888", "5.1", 5.39443, b_rows, 2u, { 16u, 16u, 0u, 3u, 0xD3000101u } },
    { G_ROW, "clr-w16-565", "5.0", 4.33043, b_rows, 2u, { 16u, 16u, 0u, 0u, 0xD3000101u } },
    { G_ROW, "clr-w32-8888", "9.1", 9.78469, b_rows, 2u, { 32u, 16u, 0u, 3u, 0xD3000101u } },
    { G_ROW, "clr-w32-565", "9.2", 8.65669, b_rows, 2u, { 32u, 16u, 0u, 0u, 0xD3000101u } },
    { G_ROW, "clr-w48-8888", "29.9", 24.985, b_rows, 2u, { 48u, 16u, 0u, 3u, 0xD3000101u } },
    { G_ROW, "clr-w48-565", "13.1", 12.985, b_rows, 2u, { 48u, 16u, 0u, 0u, 0xD3000101u } },
    { G_ROW, "clr-w64-8888", "31.5", 33.3158, b_rows, 2u, { 64u, 16u, 0u, 3u, 0xD3000101u } },
    { G_ROW, "clr-w64-565", "17.4", 17.3158, b_rows, 2u, { 64u, 16u, 0u, 0u, 0xD3000101u } },
    { G_STATE, "base-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u } },
    { G_STATE, "blend-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x21000001u, 0xDF000032u } },
    { G_STATE, "blend-add-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x21000001u, 0xDF0000A2u, 0xE1FFFFFFu } },
    { G_STATE, "blend-min-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x21000001u, 0xDF000332u } },
    { G_STATE, "atest-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x22000001u, 0xDBFF1006u } },
    { G_STATE, "atest-fail-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x22000001u, 0xDBFF0000u } },
    { G_STATE, "dither-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x20000001u } },
    { G_STATE, "fog-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x1F000001u } },
    { G_STATE, "sten-keep-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x24000001u } },
    { G_STATE, "sten-repl-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x24000001u, 0xDCFF5A01u, 0xDD020202u } },
    { G_STATE, "sten-incr-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x24000001u, 0xDD040404u } },
    { G_STATE, "sten-fail-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x24000001u, 0xDCFF0000u } },
    { G_STATE, "ctest-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x27000001u, 0xD8000003u, 0xDA00FFFFu } },
    { G_STATE, "ctest-fail-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x27000001u, 0xD8000000u } },
    { G_STATE, "logic-xor-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x28000001u, 0xE6000006u } },
    { G_STATE, "logic-copy-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x28000001u, 0xE6000003u } },
    { G_STATE, "mask-rgb-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xE80F0F0Fu } },
    { G_STATE, "mask-all-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xE8FFFFFFu, 0xE90000FFu } },
    { G_STATE, "mask-a-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xE90000FFu } },
    { G_STATE, "z-test-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x23000001u } },
    { G_STATE, "z-write-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x23000001u, 0xE7000000u } },
    { G_STATE, "z-fail-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x23000001u, 0xDE000000u } },
    { G_STATE, "blend-z-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x21000001u, 0x23000001u, 0xE7000000u } },
    { G_STATE, "blend-dith-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x21000001u, 0x20000001u } },
    { G_STATE, "aa-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0x25000001u } },
    { G_STATE, "clr-c-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xD3000101u } },
    { G_STATE, "clr-a-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xD3000201u } },
    { G_STATE, "clr-ca-8888", "0.603", 0.520522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xD3000301u } },
    { G_STATE, "clr-z-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xD3000401u } },
    { G_STATE, "clr-cz-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xD3000501u } },
    { G_STATE, "clr-caz-8888", "0.891", 0.760522, b_states, 2u, { 60u, 256u, 0u, 3u, 0xD3000701u } },
    { G_STATE, "base-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u } },
    { G_STATE, "blend-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x21000001u, 0xDF000032u } },
    { G_STATE, "blend-add-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x21000001u, 0xDF0000A2u, 0xE1FFFFFFu } },
    { G_STATE, "blend-min-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x21000001u, 0xDF000332u } },
    { G_STATE, "atest-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x22000001u, 0xDBFF1006u } },
    { G_STATE, "atest-fail-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x22000001u, 0xDBFF0000u } },
    { G_STATE, "dither-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x20000001u } },
    { G_STATE, "fog-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x1F000001u } },
    { G_STATE, "sten-keep-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x24000001u } },
    { G_STATE, "sten-repl-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x24000001u, 0xDCFF5A01u, 0xDD020202u } },
    { G_STATE, "sten-incr-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x24000001u, 0xDD040404u } },
    { G_STATE, "sten-fail-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x24000001u, 0xDCFF0000u } },
    { G_STATE, "ctest-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x27000001u, 0xD8000003u, 0xDA00FFFFu } },
    { G_STATE, "ctest-fail-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x27000001u, 0xD8000000u } },
    { G_STATE, "logic-xor-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x28000001u, 0xE6000006u } },
    { G_STATE, "logic-copy-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x28000001u, 0xE6000003u } },
    { G_STATE, "mask-rgb-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xE80F0F0Fu } },
    { G_STATE, "mask-all-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xE8FFFFFFu, 0xE90000FFu } },
    { G_STATE, "mask-a-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xE90000FFu } },
    { G_STATE, "z-test-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x23000001u } },
    { G_STATE, "z-write-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x23000001u, 0xE7000000u } },
    { G_STATE, "z-fail-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x23000001u, 0xDE000000u } },
    { G_STATE, "blend-z-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x21000001u, 0x23000001u, 0xE7000000u } },
    { G_STATE, "blend-dith-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x21000001u, 0x20000001u } },
    { G_STATE, "aa-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0x25000001u } },
    { G_STATE, "clr-c-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xD3000101u } },
    { G_STATE, "clr-a-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xD3000201u } },
    { G_STATE, "clr-ca-565", "0.445", 0.270522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xD3000301u } },
    { G_STATE, "clr-z-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xD3000401u } },
    { G_STATE, "clr-cz-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xD3000501u } },
    { G_STATE, "clr-caz-565", "0.457", 0.280522, b_states, 2u, { 60u, 256u, 0u, 0u, 0xD3000701u } },
    { G_TEX, "c-565-64", "0.61", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 0u, 6u, 6u, 0u, 0u } },
    { G_TEX, "c-565-512", "4.00", 3.60052, b_textured, 1u, { 60u, 256u, 16u, 0u, 9u, 9u, 0u, 0u } },
    { G_TEX, "c-8888-64", "6.01", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 3u, 6u, 6u, 0u, 0u } },
    { G_TEX, "c-8888-512", "7.86", 7.80052, b_textured, 1u, { 60u, 256u, 16u, 3u, 9u, 9u, 0u, 0u } },
    { G_TEX, "c-t8-512", "2.34", 1.88052, b_textured, 1u, { 60u, 256u, 16u, 5u, 9u, 9u, 0u, 0u } },
    { G_TEX, "c-8888s-512", "2.18", 2.10052, b_textured, 1u, { 60u, 256u, 16u, 3u, 9u, 9u, 1u, 0u } },
    { G_TEX, "5551-64", "0.61", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 1u, 6u, 6u, 0u, 0u } },
    { G_TEX, "5551-512", "4.01", 3.60052, b_textured, 1u, { 60u, 256u, 16u, 1u, 9u, 9u, 0u, 0u } },
    { G_TEX, "5551s-512", "1.44", 1.30052, b_textured, 1u, { 60u, 256u, 16u, 1u, 9u, 9u, 1u, 0u } },
    { G_TEX, "4444-64", "0.60", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 2u, 6u, 6u, 0u, 0u } },
    { G_TEX, "4444-512", "4.01", 3.60052, b_textured, 1u, { 60u, 256u, 16u, 2u, 9u, 9u, 0u, 0u } },
    { G_TEX, "4444s-512", "1.43", 1.30052, b_textured, 1u, { 60u, 256u, 16u, 2u, 9u, 9u, 1u, 0u } },
    { G_TEX, "t16-64", "0.60", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 6u, 6u, 6u, 0u, 0u } },
    { G_TEX, "t16-512", "4.01", 3.60052, b_textured, 1u, { 60u, 256u, 16u, 6u, 9u, 9u, 0u, 0u } },
    { G_TEX, "t32-64", "6.00", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 7u, 6u, 6u, 0u, 0u } },
    { G_TEX, "t32-512", "7.86", 7.80052, b_textured, 1u, { 60u, 256u, 16u, 7u, 9u, 9u, 0u, 0u } },
    { G_TEX, "t4-128", "0.60", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 4u, 7u, 7u, 0u, 0u } },
    { G_TEX, "t4-256", "1.51", 1.14052, b_textured, 1u, { 60u, 256u, 16u, 4u, 8u, 8u, 0u, 0u } },
    { G_TEX, "t4s-128", "0.60", 0.650522, b_textured, 1u, { 60u, 256u, 16u, 4u, 7u, 7u, 1u, 0u } },
    { G_TEX, "t4s-256", "0.85", 0.650522, b_textured, 1u, { 60u, 256u, 16u, 4u, 8u, 8u, 1u, 0u } },
    { G_TEX, "t8s-64", "0.60", 0.880522, b_textured, 1u, { 60u, 256u, 16u, 5u, 6u, 6u, 1u, 0u } },
    { G_TEX, "t8s-128", "0.85", 0.880522, b_textured, 1u, { 60u, 256u, 16u, 5u, 7u, 7u, 1u, 0u } },
    { G_TEX, "t8s-256", "1.06", 0.880522, b_textured, 1u, { 60u, 256u, 16u, 5u, 8u, 8u, 1u, 0u } },
    { G_TEX, "565s-128", "1.43", 1.30052, b_textured, 1u, { 60u, 256u, 16u, 0u, 7u, 7u, 1u, 0u } },
    { G_TEX, "565s-256", "1.44", 1.30052, b_textured, 1u, { 60u, 256u, 16u, 0u, 8u, 8u, 1u, 0u } },
    { G_TEX, "8888s-32", "0.60", 2.10052, b_textured, 1u, { 60u, 256u, 16u, 3u, 5u, 5u, 1u, 0u } },
    { G_TEX, "8888-8", "0.60", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 3u, 3u, 3u, 0u, 0u } },
    { G_TEX, "8888-16", "0.60", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 3u, 4u, 4u, 0u, 0u } },
    { G_TEX, "8888-32", "0.60", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 3u, 5u, 5u, 0u, 0u } },
    { G_TEX, "565-16", "0.60", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 0u, 4u, 4u, 0u, 0u } },
    { G_TEX, "565-32", "0.60", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 0u, 5u, 5u, 0u, 0u } },
    { G_TEX, "t8-32", "0.60", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 5u, 5u, 5u, 0u, 0u } },
    { G_TEX, "8888-64x32", "0.60", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 3u, 6u, 5u, 0u, 0u } },
    { G_TEX, "8888-32x64", "0.60", 5.25052, b_textured, 1u, { 60u, 256u, 16u, 3u, 5u, 6u, 0u, 0u } },
    { G_TEX, "8888-512x64", "7.50", 7.80052, b_textured, 1u, { 60u, 256u, 16u, 3u, 9u, 6u, 0u, 0u } },
    { G_TEX, "8888-64x512", "6.31", 7.80052, b_textured, 1u, { 60u, 256u, 16u, 3u, 6u, 9u, 0u, 0u } },
    { G_TEX, "8888-256x128", "7.01", 6.90052, b_textured, 1u, { 60u, 256u, 16u, 3u, 8u, 7u, 0u, 0u } },
    { G_TEX, "8888-128x256", "6.59", 6.90052, b_textured, 1u, { 60u, 256u, 16u, 3u, 7u, 8u, 0u, 0u } },
    { G_TEX, "565-512x64", "1.40", 3.60052, b_textured, 1u, { 60u, 256u, 16u, 0u, 9u, 6u, 0u, 0u } },
    { G_TEX, "565-64x512", "3.39", 3.60052, b_textured, 1u, { 60u, 256u, 16u, 0u, 6u, 9u, 0u, 0u } },
    { G_TEX, "565-128x64", "1.31", 3.20052, b_textured, 1u, { 60u, 256u, 16u, 0u, 7u, 6u, 0u, 0u } },
    { G_TEX, "t8-512x64", "0.95", 1.88052, b_textured, 1u, { 60u, 256u, 16u, 5u, 9u, 6u, 0u, 0u } },
    { G_TEX, "t8-64x512", "1.97", 1.88052, b_textured, 1u, { 60u, 256u, 16u, 5u, 6u, 9u, 0u, 0u } },
    { G_TEX, "t8-128x64", "0.60", 1.07052, b_textured, 1u, { 60u, 256u, 16u, 5u, 7u, 6u, 0u, 0u } },
    { G_TEX, "t8s-512x256", "1.03", 0.880522, b_textured, 1u, { 60u, 256u, 16u, 5u, 9u, 8u, 1u, 0u } },
    { G_TEX, "t4-512x256", "1.54", 1.14052, b_textured, 1u, { 60u, 256u, 16u, 4u, 9u, 8u, 0u, 0u } },
    { G_TEX, "8888-512-mag", "8.59", 8.58052, b_textured, 1u, { 60u, 256u, 16u, 3u, 9u, 9u, 0u, 0x100u } },
    { G_TEX, "8888-512-min", "7.85", 8.58052, b_textured, 1u, { 60u, 256u, 16u, 3u, 9u, 9u, 0u, 0x001u } },
    { G_TEX, "8888-512-lin", "8.59", 8.58052, b_textured, 1u, { 60u, 256u, 16u, 3u, 9u, 9u, 0u, 0x101u } },
    { G_TEX, "t8s-256-lin", "1.11", 0.968522, b_textured, 1u, { 60u, 256u, 16u, 5u, 8u, 8u, 1u, 0x101u } },
    { G_TEX, "4444s-256-lin", "1.52", 1.43052, b_textured, 1u, { 60u, 256u, 16u, 2u, 8u, 8u, 1u, 0x101u } },
    { G_TEX, "565-64-lin", "0.61", 0.520522, b_textured, 1u, { 60u, 256u, 16u, 0u, 6u, 6u, 0u, 0x101u } },
    { G_TEX, "8888s-64-lin", "2.25", 2.31052, b_textured, 1u, { 60u, 256u, 16u, 3u, 6u, 6u, 1u, 0x101u } },
    { G_TEX, "8888-512-half", "2.52", 7.80052, b_textured, 1u, { 60u, 256u, 8u, 3u, 9u, 9u, 0u, 0u } },
    { G_TEX, "8888-512-halflin", "3.03", 8.58052, b_textured, 1u, { 60u, 256u, 8u, 3u, 9u, 9u, 0u, 0x101u } },
    { G_TEX, "8888-512-x2", "29.8", 7.80052, b_textured, 1u, { 60u, 256u, 32u, 3u, 9u, 9u, 0u, 0u } },
    { G_TEX, "8888-512-x4", "236", 7.81589, b_textured, 1u, { 60u, 256u, 64u, 3u, 9u, 9u, 0u, 0u } },
    { G_PAL, "clut32-1", "65", 78.8727, b_palettes, 16u, { 3u, 1u } },
    { G_PAL, "clut32-2", "61", 85.23, b_palettes, 16u, { 3u, 2u } },
    { G_PAL, "clut32-4", "72", 97.9447, b_palettes, 16u, { 3u, 4u } },
    { G_PAL, "clut32-8", "89", 123.374, b_palettes, 16u, { 3u, 8u } },
    { G_PAL, "clut32-16", "136", 174.233, b_palettes, 16u, { 3u, 16u } },
    { G_PAL, "clut32-32", "201", 275.95, b_palettes, 16u, { 3u, 32u } },
    { G_PAL, "clut16-1", "65", 85.23, b_palettes, 16u, { 0u, 1u } },
    { G_PAL, "clut16-2", "61", 97.9447, b_palettes, 16u, { 0u, 2u } },
    { G_PAL, "clut16-4", "72", 123.374, b_palettes, 16u, { 0u, 4u } },
    { G_PAL, "clut16-8", "89", 174.233, b_palettes, 16u, { 0u, 8u } },
    { G_PAL, "clut16-16", "136", 275.95, b_palettes, 16u, { 0u, 16u } },
    { G_PAL, "clut16-32", "201", 479.385, b_palettes, 16u, { 0u, 32u } },
    { G_SWITCH, "sw-none-8888", "281", 1404.05, b_switches, 2u, { 0u, 3u } },
    { G_SWITCH, "sw-none-t8", "79", 146.19, b_switches, 2u, { 0u, 5u } },
    { G_SWITCH, "sw-flush-8888", "1696", 1406.08, b_switches, 2u, { 1u, 3u } },
    { G_SWITCH, "sw-flush-t8", "473", 148.22, b_switches, 2u, { 1u, 5u } },
    { G_SWITCH, "sw-tex-8888", "1710", 1408.11, b_switches, 2u, { 2u, 3u } },
    { G_SWITCH, "sw-tex-t8", "474", 150.25, b_switches, 2u, { 2u, 5u } },
    { G_T, "t1-nop", "2.062", 2.03, b_words, 1u, { 0u } },
    { G_T, "t2-state", "2.029", 2.03, b_words, 1u, { 1u } },
    { G_T, "t3-matrix", "2.039", 2.03, b_words, 1u, { 2u } },
    { G_T, "t4-clear-c8888", "0.478", 0.506221, b_strips, 1u, { 0x101u, 0xD2000003u, 0u, 0u, 0u, 1u } },
    { G_T, "t4-clear-cz8888", "0.756", 0.760538, b_strips, 1u, { 0x501u, 0xD2000003u, 0u, 0u, 0u, 1u } },
    { G_T, "t4-clear-c5650", "0.270", 0.270538, b_strips, 1u, { 0x101u, 0xD2000000u, 0u, 0u, 0u, 1u } },
    { G_T, "t4-clear-cz5650", "0.282", 0.280538, b_strips, 1u, { 0x501u, 0xD2000000u, 0u, 0u, 0u, 1u } },
    { G_T, "s1-8x256", "0.40", 0.428543, b_square, 1u, { 8u } },
    { G_T, "s1-16x256", "0.34", 0.366043, b_square, 1u, { 16u } },
    { G_T, "s1-32x256", "0.30", 0.334793, b_square, 1u, { 32u } },
    { G_T, "s1-64x256", "0.51", 0.549543, b_square, 1u, { 64u } },
    { G_T, "s1-128x256", "0.52", 0.549543, b_square, 1u, { 128u } },
    { G_T, "s1-256x256", "0.52", 0.549543, b_square, 1u, { 256u } },
    { G_T, "t6-tri1px", "18.38", 18.3626, b_pixel_triangles, 1u, { 0u } },
    { G_T, "t6-tri1px-perprim", "82.91", 84.42, b_pixel_triangles, 1u, { 1u } },
    { G_T, "t7-list", "6.17", 6.18345, b_vertices, 2u, { PF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t7-strip", "6.09", 6.18345, b_vertices, 2u, { PF, 0u, PLAIN, 0u, 0u, 4u } },
    { G_T, "t7-indexed", "38.73", 38.9861, b_vertices, 2u, { PF | IX(2), 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t8-pos16", "5.02", 5.08345, b_vertices, 2u, { P16, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t8-pos8", "9.39", 9.48345, b_vertices, 2u, { P8, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t8-color", "8.14", 8.18345, b_vertices, 2u, { PF | C8888, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t8-uv", "10.17", 10.2335, b_vertices, 2u, { PF | TF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t8-normal", "12.22", 12.2835, b_vertices, 2u, { PF | NF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t8-full", "18.34", 18.3335, b_vertices, 2u, { PF | TF | C8888 | NF, 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t9-lights0", "12.21", 12.2835, b_vertices, 2u, { PF | NF, 0u, LIT(0u), 0u, 0u, 3u } },
    { G_T, "t9-lights1", "12.23", 12.2835, b_vertices, 2u, { PF | NF, 0u, LIT(1u), 0u, 0u, 3u } },
    { G_T, "t9-lights4", "13.38", 13.4835, b_vertices, 2u, { PF | NF, 0u, LIT(4u), 0u, 0u, 3u } },
    { G_T, "t10-weights1", "10.66", 16.7835, b_vertices, 2u, { PF | WT(3, 1), 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t10-weights4", "31.26", 37.7835, b_vertices, 2u, { PF | WT(3, 4), 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t10-weights8", "59.35", 65.7835, b_vertices, 2u, { PF | WT(3, 8), 0u, PLAIN, 0u, 0u, 3u } },
    { G_T, "t12-base", "0.478", 0.50619, b_strips, 1u, { 0u, 0u, 0u, 0u, 0u, 0u } },
    { G_T, "t12-blend", "0.478", 0.50619, b_strips, 1u, { 0x21000001u, 0xDF000032u, 0u, 0u, 0u, 0u } },
    { G_T, "t12-alphatest", "0.478", 0.50619, b_strips, 1u, { 0x22000001u, 0xDBFF1006u, 0u, 0u, 0u, 0u } },
    { G_T, "t12-depth", "0.756", 0.760506, b_strips, 1u, { 0x23000001u, 0xE7000000u, 0u, 0u, 0u, 0u } },
    { G_T, "t12-dither", "0.478", 0.50619, b_strips, 1u, { 0x20000001u, 0u, 0u, 0u, 0u, 0u } },
    { G_T, "t12-xfbase", "0.478", 0.505677, b_strips, 1u, { 0u, 0u, 0u, 0u, 1u, 0u } },
    { G_T, "t12-fog", "0.478", 0.505677, b_strips, 1u, { 0x1F000001u, 0u, 0u, 0u, 1u, 0u } },
    { G_T, "t13-clut16", "5.25", 5.58063, b_palettes, 1u, { 3u, 2u, 1u } },
    { G_T, "t13-clut256", "0.886", 1.09379, b_palettes, 1u, { 3u, 32u, 1u } },
    { G_T, "t14-copy-ram", "0.677", 0.680008, b_transfers, 1u, { 0u } },
    { G_T, "t14-copy-vram", "0.442", 0.440008, b_transfers, 1u, { 1u } },
    { G_T_TEX, "t11-5650-64-nearest", "0.478", 0.506174, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 6u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-5650-64-linear", "0.478", 0.506174, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 6u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-5650-512-nearest", "3.60", 3.60049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 9u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-5650-512-linear", "4.11", 3.96049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 9u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-5650s-64-nearest", "0.478", 1.30049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 6u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-5650s-64-linear", "0.478", 1.43049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 6u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-5650s-512-nearest", "1.260", 1.30049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 9u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-5650s-512-linear", "1.426", 1.43049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 9u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-8888-64-nearest", "5.17", 5.25049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 6u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-8888-64-linear", "5.25", 5.77549, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 6u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-8888-512-nearest", "7.77", 7.80049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 9u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-8888-512-linear", "8.50", 8.58049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 9u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-8888s-64-nearest", "1.878", 2.10049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 6u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-8888s-64-linear", "1.904", 2.31049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 6u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-8888s-512-nearest", "2.044", 2.10049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 9u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-8888s-512-linear", "2.185", 2.31049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 9u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-t4-64-nearest", "0.478", 0.506174, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 6u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-t4-64-linear", "0.478", 0.506174, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 6u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-t4-512-nearest", "1.139", 1.14049, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 9u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-t4-512-linear", "1.490", 1.25449, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 9u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-t4s-64-nearest", "0.478", 0.650491, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 6u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-t4s-64-linear", "0.478", 0.715491, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 6u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-t4s-512-nearest", "0.654", 0.650491, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 9u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-t4s-512-linear", "0.775", 0.715491, b_strips_textured, 1u, { 0u, 0u, 0u, 4u, 9u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-t8-64-nearest", "0.478", 0.506174, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 6u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-t8-64-linear", "0.478", 0.506174, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 6u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-t8-512-nearest", "1.870", 1.88049, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 9u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-t8-512-linear", "2.324", 2.06849, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 9u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-t8s-64-nearest", "0.478", 0.880491, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 6u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-t8s-64-linear", "0.479", 0.968491, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 6u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-t8s-512-nearest", "0.857", 0.880491, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 9u, 0u, 1u, 0u } },
    { G_T_TEX, "t11-t8s-512-linear", "0.991", 0.968491, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 9u, 0u, 1u, 0x101u } },
    { G_T_TEX, "t11-dxt1-64-nearest", "2.194", 2.20049, b_strips_textured, 1u, { 0u, 0u, 0u, 8u, 6u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-dxt1-64-linear", "2.221", 2.42049, b_strips_textured, 1u, { 0u, 0u, 0u, 8u, 6u, 0u, 0u, 0x101u } },
    { G_T_TEX, "t11-dxt1-512-nearest", "2.425", 2.43049, b_strips_textured, 1u, { 0u, 0u, 0u, 8u, 9u, 0u, 0u, 0u } },
    { G_T_TEX, "t11-dxt1-512-linear", "2.609", 2.67349, b_strips_textured, 1u, { 0u, 0u, 0u, 8u, 9u, 0u, 0u, 0x101u } },
    { G_T_TEX, "s3-tex-8888-128", "6.24", 6.30049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 7u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-8888-256", "6.74", 6.90049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 8u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-8888s-128", "2.045", 2.10049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 7u, 0u, 1u, 0u } },
    { G_T_TEX, "s3-tex-8888s-256", "2.045", 2.10049, b_strips_textured, 1u, { 0u, 0u, 0u, 3u, 8u, 0u, 1u, 0u } },
    { G_T_TEX, "s3-tex-5650-128", "3.00", 3.20049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 7u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-5650-256", "3.32", 3.40049, b_strips_textured, 1u, { 0u, 0u, 0u, 0u, 8u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-t8-128", "1.041", 1.07049, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 7u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-t8-256", "1.791", 1.86049, b_strips_textured, 1u, { 0u, 0u, 0u, 5u, 8u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-dxt1-128", "2.405", 2.40049, b_strips_textured, 1u, { 0u, 0u, 0u, 8u, 7u, 0u, 0u, 0u } },
    { G_T_TEX, "s3-tex-dxt1-256", "2.411", 2.60049, b_strips_textured, 1u, { 0u, 0u, 0u, 8u, 8u, 0u, 0u, 0u } },
};
#define CELLS (sizeof s_cells / sizeof s_cells[0])

/* The clocks of one unit, as the probe takes them. */
static double cell_clk(const Cell *c) {
    const uint32_t rows = c->group == G_T || c->group == G_T_TEX ? 272u : 256u;
    begin(rows);
    const double units = c->build(c->a, c->passes), once = finish();
    /* The square cells give the whole list's time. For 8888-512-x4 only the small list ended. */
    if (c->build == b_square || c->a[2] == 64u) return (once + ge_timing_list_clk()) / units;
    begin(rows);
    const double units4 = c->build(c->a, 4u * c->passes), four = finish();
    return (four - once) / (units4 - units);
}

/* Half a unit of the last digit of a published number. */
static double half_digit(const char *psp) {
    const char *dot = strchr(psp, '.');
    double half = 0.5;
    for (const char *p = dot ? dot + 1 : ""; *p; p++) half /= 10.0;
    return half;
}

static void test_table(int values_only) {
    int group = -1, wrong = 0, cells[G_COUNT] = { 0 };
    double worst[G_COUNT] = { 0 }, worst_before[G_COUNT] = { 0 };
    /* No pixel is drawn here: the cost comes before the backend is asked ("backend" below). */
    ge_set_gpu_hooks(&s_taker);
    for (size_t i = 0; i < CELLS; i++) {
        const Cell *c = &s_cells[i];
        const double now = cell_clk(c);
        if (values_only) {
            printf("%s %.17g\n", c->name, now);
            continue;
        }
        const double psp = atof(c->psp), ratio = now / psp, limit = s_group[c->group].spread * psp + half_digit(c->psp);
        if (c->group != group) {
            group = c->group;
            printf("\n%s\n  within %.1f %% and half the last digit (%s)\n  %-20s %8s %9s %9s  %10s  %7s\n", s_group[group].title,
                   s_group[group].spread * 100.0, s_group[group].spread_of, "cell", "PSP", "before", "now", "before/PSP", "now/PSP");
        }
        cells[group]++;
        worst[group] = fmax(worst[group], fabs(ratio - 1.0));
        worst_before[group] = fmax(worst_before[group], fmax(c->before / psp, psp / c->before));
        printf("  %-20s %8s %9.3f %9.3f  %10.3f  %7.3f\n", c->name, c->psp, c->before, now, c->before / psp, ratio);
        if (!(fabs(now - psp) <= limit)) {
            wrong++;
            s_fail++;
            fprintf(stderr, "ge time model selftest: FAIL table    %s: the PSP takes %s clocks, the model %.3f (%.3f, limit %.3f)\n",
                    c->name, c->psp, now, ratio, limit);
        }
    }
    ge_set_gpu_hooks(NULL);
    if (values_only) return;
    printf("\n");
    for (int g = 0; g < G_COUNT; g++)
        printf("  %-76s %3d cells, worst %4.1f %% off (before: a factor of %.2f)\n", s_group[g].title, cells[g], worst[g] * 100.0,
               worst_before[g]);
    printf("ge time model selftest: %s table    %zu of the PSP's %zu cells within the spread of two boots\n", wrong ? "FAIL" : "PASS",
           CELLS - (size_t)wrong, CELLS);
}

/* ---- What the table does not ask ---- */

/* Full-screen sprites, 30000 a PRIM: one PRIM costs about half of 2^32 clocks. */
static void at_screen(const uint32_t *a, uint32_t i, float p[4]) {
    (void)a;
    p[0] = (i & 1u) ? 480.0f : 0.0f;
    p[1] = (i & 1u) ? 272.0f : 0.0f;
}
static double large(uint32_t times) {
    begin(272u);
    prims(6u, THROUGH | P16 | C8888, 60000u, times);
    return finish();
}
static void test_large(void) {
    ge_set_gpu_hooks(&s_taker);
    pack(THROUGH | P16 | C8888, at_screen, NULL, 60000u);
    const double none = large(0u), one = large(1u) - none;
    int ok = one > 0.9e9;
    double last = one;
    for (uint32_t n = 2; n <= 64u && ok; n *= 2u) {
        last = large(n) - none;
        ok = fabs(last / (one * n) - 1.0) < 1e-9;
    }
    ge_set_gpu_hooks(NULL);
    char what[200];
    snprintf(what, sizeof what, "30000 full screens cost %.0f clocks, 64 times as many %.0f: more than 2^32 (%.0f) and 64 times the cost",
             one, last, 4294967296.0);
    check(ok && last > 8.0 * 4294967296.0, "large", what);
}

static uint64_t vram_hash(void) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t *at = SR_HOST(0x04000000u + FB);
    for (size_t i = 0; i < 512u * 272u * 4u; i++) { h ^= at[i]; h *= 1099511628211ull; }
    return h;
}

/* A small scene of every kind the model charges. */
static double scene(void) {
    static const uint32_t tile[8] = { 60u, 64u, 16u, 5u, 7u, 7u, 1u, 0x101u }, line[3] = { 32u, 128u, 0u }, half[4] = { 60u, 64u, 0u, 1u };
    static const uint32_t patch[5] = { 0u, 4u, 4u, 4u, PF }, lit[6] = { PF | NF, 0u, LIT(4u), 0x100u, 0u, 3u };
    memset(SR_HOST(0x04000000u + FB), 0, 512u * 272u * 4u);
    double clk = 0.0;
    begin(256u); (void)b_textured(tile, 2u); clk += finish();
    begin(256u); (void)b_lines(line, 1u); clk += finish();
    begin(256u); (void)b_spans(half, 1u); clk += finish();
    begin(256u); (void)b_patches(patch, 3u); clk += finish();
    begin(256u); (void)b_vertices(lit, 1u); clk += finish();
    return clk;
}

static void test_off(void) {
    const double on = scene();
    const uint64_t drawn = vram_hash();
    ge_timing_set_enabled(0);
    const double off = scene();
    const uint64_t drawn_off = vram_hash();
    /* Every word of the scene's lists but FINISH and END. */
    begin(256u);
    const double words = (s_pc - LIST) / 4u * 2.03;
    begin(256u);
    const double empty = finish();
    ge_timing_set_enabled(1);
    check(drawn == drawn_off && off < 0.1 * on && fabs(empty - words) < 1e-6, "off",
          "with the model off the scene draws the same bytes, and a list costs its command words alone");
}

static void test_backend(void) {
    const double drawn = scene();
    s_taken = 0;
    ge_set_gpu_hooks(&s_taker);
    const double taken = scene();
    ge_set_gpu_hooks(NULL);
    check(s_taken > 300u && drawn == taken, "backend", "a backend that takes every primitive is charged what ge.c's own renderer is");
}

/* A sprite of 64 x 64 texels of CLUT8 (4 KiB) in a list of its own. */
static double one_sprite(int flush) {
    static const uint32_t tile[3] = { 64u, 64u, 16u };
    begin(256u);
    pack(THROUGH | P16 | T16, at_tile, tile, 2u);
    w(0x1e, 1); w(0xc3, 5); w_addr(0xa0, 0xa8, TEX, 64u); w(0xb8, 6u << 8 | 6u);
    w(flush ? 0xcb : 0x00, 0);
    prims(6u, THROUGH | P16 | T16, 2u, 1u);
    return finish();
}
static void test_cache(void) {
    const double cold = one_sprite(1), warm = one_sprite(0), again = one_sprite(0), flushed = one_sprite(1);
    /* 4 x 8 lines of 16 bytes by 8 rows. */
    const double line = (cold - warm) / 32.0;
    char what[160];
    snprintf(what, sizeof what, "a texture of 4 KiB stays in the cache across lists, and a TEXFLUSH costs its 32 lines again (%.0f clocks each)", line);
    check(warm == again && cold == flushed && line > 150.0 && line < 210.0, "cache", what);
}

/* One primitive of float corners in through mode, in a list of its own; `state` is one more command word, or 0. */
static float s_corner[3][2];
static void at_corner(const uint32_t *a, uint32_t i, float p[4]) {
    (void)a;
    p[0] = s_corner[i][0];
    p[1] = s_corner[i][1];
}
static double one_prim(uint32_t type, uint32_t state, float x0, float y0, float x1, float y1, float x2, float y2) {
    const float corner[3][2] = { { x0, y0 }, { x1, y1 }, { x2, y2 } };
    const uint32_t count = type == 3u ? 3u : 2u;
    memcpy(s_corner, corner, sizeof s_corner);
    begin(256u);
    pack(THROUGH | PF, at_corner, NULL, count);
    w(state >> 24, state);
    prims(type, THROUGH | PF, count, 1u);
    return finish();
}
static void test_clip(void) {
    enum { LINE = 1, TRIANGLE = 3, SPRITE = 6 };
    const uint32_t no_columns = 0xd4000000u | 500u, no_rows = 0xd4000000u | 300u << 10, cull = 0x1d000001u;
    const float far_off = 1e30f, nan_ = (float)NAN;
    ge_set_gpu_hooks(&s_taker);   /* the cost alone is asked for */
    const double sprite = one_prim(SPRITE, 0u, 0, 0, 64, 64, 0, 0), line = one_prim(LINE, 0u, 10, 0, 10, 100, 0, 0);
    const double triangle = one_prim(TRIANGLE, 0u, 0, 0, 64, 0, 0, 64);
    /* Nothing inside: the PRIM and its vertices. */
    const double none2 = one_prim(SPRITE, 0u, 500, 0, 600, 64, 0, 0), none3 = one_prim(TRIANGLE, 0u, 500, 0, 600, 0, 500, 64);
    int ok = sprite > none2 + 1000.0 && triangle > none3 + 500.0 && line > none2 + 100.0;
    ok = ok && one_prim(SPRITE, 0u, -64, 0, 64, 64, 0, 0) == sprite && one_prim(SPRITE, 0u, 0, -64, 64, 64, 0, 0) == sprite;
    ok = ok && one_prim(LINE, 0u, 10, -100, 10, 100, 0, 0) == line;
    for (uint32_t i = 0; i < 2u; i++) {
        const uint32_t state = i ? no_rows : no_columns;
        ok = ok && one_prim(SPRITE, state, 0, 0, 64, 64, 0, 0) == none2 && one_prim(LINE, state, 10, 0, 10, 100, 0, 0) == none2 &&
             one_prim(TRIANGLE, state, 0, 0, 64, 0, 0, 64) == none3;
    }
    const double one_way = one_prim(TRIANGLE, cull, 0, 0, 64, 0, 0, 64), other_way = one_prim(TRIANGLE, cull, 0, 0, 0, 64, 64, 0);
    ok = ok && fmin(one_way, other_way) == none3 && fmax(one_way, other_way) == triangle;
    const double screen = one_prim(SPRITE, 0u, 0, 0, 480, 256, 0, 0);
    const double odd[] = {
        one_prim(LINE, 0u, -far_off, 10, far_off, 20, 0, 0), one_prim(LINE, 0u, 10, -far_off, 20, far_off, 0, 0),
        one_prim(LINE, 0u, nan_, 10, 50, 20, 0, 0), one_prim(LINE, 0u, 10, 10, 50, nan_, 0, 0),
        one_prim(SPRITE, 0u, -far_off, 0, far_off, 20, 0, 0), one_prim(SPRITE, 0u, nan_, 0, 50, 20, 0, 0),
        one_prim(TRIANGLE, 0u, -far_off, 0, far_off, 0, 0, far_off), one_prim(TRIANGLE, 0u, 0, nan_, 50, 20, 0, 60),
    };
    for (size_t i = 0; i < sizeof odd / sizeof odd[0]; i++) ok = ok && odd[i] >= none2 && odd[i] <= screen;
    ge_set_gpu_hooks(NULL);
    check(ok, "clip", "what is outside the scissor or culled costs its vertices alone, and far or odd corners no more than a screen");
}

int main(int argc, char **argv) {
    const int values_only = argc > 1 && strcmp(argv[1], "--values") == 0;
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) { fprintf(stderr, "ge_time_model_selftest: no guest arena\n"); return 2; }
    g_mem = arena + 0x08000000u;
    ge_timing_set_enabled(1);
    test_table(values_only);
    if (!values_only) {
        test_large();
        test_off();
        test_backend();
        test_cache();
        test_clip();
        if (s_fail) fprintf(stderr, "ge time model selftest: %d failure(s)\n", s_fail);
        else printf("ge time model selftest: PASS\n");
    }
    free(arena);
    return s_fail ? 1 : 0;
}
