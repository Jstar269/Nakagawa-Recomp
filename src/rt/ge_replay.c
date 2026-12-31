// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* setenv under strict C */
#endif

#include "ge_capture.h"
#include "ge_shared.h"
#include "ge_thread.h"
#include "recomp.h"
#include "gpu_sdl3vk/ge_gpu.h"
#include "gpu_sdl3vk/sdl3vk.h"

#include <SDL3/SDL_timer.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef SR_GE_RENDERER_SEAM
#include "ge_renderer.h"
#define REPLAY_RENDERER(op) (ge_renderer_get()->op)
#define REPLAY_RENDERER_HOOKS() ge_renderer_get()->hooks()
#else
#define REPLAY_RENDERER(op) gegpu_##op
#define REPLAY_RENDERER_HOOKS() ge_get_gpu_hooks()
#endif

/* Standalone support required by recomp.h's checked memory accessors. The replay owns a
 * private guest arena and deliberately does not link generated game code or HLE state. */
uint8_t *g_mem;
uint32_t g_sr_debug;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_metadata_watch;
int g_sr_heap_watch_storage;
int g_hle_depth;
CpuState *s_cpu;

/* Store-context / last-writer diagnostic state referenced by ge.c. The replay links the
 * production GE object but not debug.c, so it supplies the same inert definitions that
 * gpu_coherence_selftest.c does. Without these the target does not link at all. */
int g_sr_last_writer_enabled_storage;
uint32_t g_sr_store_context_pc_storage;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset;
unsigned g_sr_store_context_mem_words;
/* Read by recomp.h's sr_log_mem_watch_context, which ge.o's checked stores call. At -O2 the
 * optimizer folds the reference away, which hid the missing definitions; an instrumented
 * (--coverage) build keeps it in a .constprop clone, and the link failed (#2394). */
uint32_t g_sr_mem_watch_context_pc;
unsigned g_sr_mem_watch_context_limit;
unsigned g_sr_mem_watch_context_count;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value;

void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)addr; (void)width; (void)value; (void)pc;
}
void sr_add_mem_watch(uint32_t start, uint32_t end, const char *label) {
    (void)start; (void)end; (void)label;
}
int sr_find_last_writer(uint32_t addr, uint32_t width,
                        uint32_t *write_addr, uint32_t *write_width,
                        uint32_t *value, uint32_t *pc) {
    (void)addr; (void)width; (void)write_addr; (void)write_width;
    (void)value; (void)pc;
    return 0;
}

void sr_oor(uint32_t addr, uint32_t value, int store) {
    fprintf(stderr, "ge_replay: out-of-range %s addr=0x%08x value=0x%08x\n",
            store ? "write" : "read", addr, value);
}
void sr_heap_note_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)addr; (void)width; (void)value; (void)pc;
}
void sr_heap_note_bulk_write(uint32_t addr, uint32_t width, uint32_t pc) {
    (void)addr; (void)width; (void)pc;
}
uint32_t sched_current_uid(void) { return 0; }
uint32_t sr_get_ge_status(void) { return 0; }

static void unpack(uint32_t raw, uint32_t fmt, unsigned char rgb[3]) {
    uint32_t r, g, b;
    switch (fmt & 3u) {
        case 0: r = raw & 31u; g = (raw >> 5) & 63u; b = (raw >> 11) & 31u;
                r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2); break;
        case 1: r = raw & 31u; g = (raw >> 5) & 31u; b = (raw >> 10) & 31u;
                r = (r << 3) | (r >> 2); g = (g << 3) | (g >> 2); b = (b << 3) | (b >> 2); break;
        case 2: r = (raw & 15u) * 17u; g = ((raw >> 4) & 15u) * 17u; b = ((raw >> 8) & 15u) * 17u; break;
        default: r = raw & 255u; g = (raw >> 8) & 255u; b = (raw >> 16) & 255u; break;
    }
    rgb[0] = (unsigned char)r; rgb[1] = (unsigned char)g; rgb[2] = (unsigned char)b;
}

static int write_ppm(const char *path, const GeState *state) {
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    uint32_t base = ge_fb_addr_of(state);   /* where ge.c drew: a RAM target stays in RAM */
    uint32_t stride = state->fbw ? state->fbw : 512u;
    uint32_t bpp = (state->fbfmt & 3u) == 3u ? 4u : 2u;
    int ok = fprintf(file, "P6\n480 272\n255\n") > 0;
    for (uint32_t y = 0; ok && y < 272; y++) {
        for (uint32_t x = 0; x < 480; x++) {
            uint32_t addr = base + (y * stride + x) * bpp;
            uint32_t raw = bpp == 4 ? sr_r32(addr) : sr_r16(addr);
            unsigned char rgb[3];
            unpack(raw, state->fbfmt, rgb);
            if (fwrite(rgb, 1, sizeof(rgb), file) != sizeof(rgb)) { ok = 0; break; }
        }
    }
    if (fclose(file) != 0) ok = 0;
    return ok;
}

/* The 2 MiB of VRAM as a CPU reads it, depth surfaces included. */
static int write_vram(const char *path) {
    enum { VRAM_BYTES = 0x00200000 };
    uint8_t *bytes = (uint8_t *)malloc(VRAM_BYTES);
    FILE *file = bytes ? fopen(path, "wb") : NULL;
    int ok = file && sr_guest_copy_in(bytes, 0x04000000u, VRAM_BYTES) &&
             fwrite(bytes, 1, VRAM_BYTES, file) == VRAM_BYTES;
    if (file && fclose(file) != 0) ok = 0;
    free(bytes);
    return ok;
}

/* A whole decimal count: digits only, nothing after them, inside unsigned long. strtoul alone
 * would take "5x" as 5, "1e6" as 1 and "-1" as ULONG_MAX. */
static int replay_parse_count(const char *text, unsigned long *out) {
    char *end = NULL;
    if (!text || text[0] < '0' || text[0] > '9') return 0;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno == ERANGE || !end || *end != '\0') return 0;
    *out = value;
    return 1;
}

static void usage(const char *exe) {
    fprintf(stderr, "usage: %s <fixture.ngef> [--backend software|vulkan] [--repeat N] [--output frame.ppm] [--runs]\n"
                    "         [--vram vram.bin] [--ge-thread]\n"
                    "       %s <fixture.ngef> --first-bad-draw [--mode auto|linear|bisect] [--report PREFIX]\n"
                    "         (either Vulkan form also takes --dst-read snapshot|interlock: SR_GPU_DST_READ)\n"
                    "       %s --write-synthetic <fixture.ngef> [basic|overlap|wide|past|narrow|empty|many|deep|stall]\n"
                    "       %s --fbd-self-check\n", exe, exe, exe, exe);
}

/* ---- --first-bad-draw (#2141) ---------------------------------------------------------------
 * The software GE in ge.c is the Vulkan backend's reference (gpu_sdl3vk/README.md). This mode
 * replays a prefix of the capture's draws through each renderer in turn, in this one process,
 * and compares guest VRAM afterwards: every colour target, depth buffer and block-transfer
 * destination the prefix used. A prefix stops before a draw command (ge_set_draw_observer), so
 * the Vulkan backend batches and flushes exactly as in a full replay up to that point and
 * materializes there, as it does at every flush point.
 *
 * - linear: prefixes 0, 1, 2, ... until one differs; exact for any frame.
 * - bisect: halves the prefix, about log2(draws) replays per renderer. It finds a draw whose
 *   prefix differs while the prefix before it does not, which is the first bad draw when a
 *   difference persists to the end of the frame; a later draw can paint one over, and linear
 *   mode checks every prefix.
 * - auto (the default): linear up to FBD_AUTO_LINEAR_MAX draws, bisect above.
 *
 * A difference gpu_sdl3vk/README.md documents is counted under that rule's name, never as a
 * pass or a failure. One rule exists: "blend-2lsb", fixed-function blends differ from the
 * software blender's truncating products by at most 2 LSB. It covers a colour pixel only when
 * the prefix ran a blended draw, its alpha (stencil) is equal, and each colour channel is
 * within 2 LSB on an 8-bit channel or 1 LSB on a narrower one (a 2 LSB change of the 8-bit
 * result moves a truncated narrower channel by at most 1). Every other difference counts. */
#define FBD_AUTO_LINEAR_MAX 256ul
#define FBD_MAX_REGIONS 32
#define FBD_MAX_GAPS 8
#define FBD_MAX_SIDE 1024u      /* scissor and transfer coordinates are 10 bits */
#define FBD_DEPTH_STRIDE 512u   /* ge.c's software depth buffer: 272 rows of 512 */
#define FBD_DEPTH_ROWS 272u
#define FBD_RASTER_W 512u       /* the widest target either renderer draws (ge.c raster_columns) */
#define FBD_RASTER_H 272u       /* ge.c rasterizes rows 0..271 (the scissor clamp in tri, */
                                /* sprite and the clear fill) */

enum { FBD_KIND_COLOR, FBD_KIND_DEPTH, FBD_KIND_XFER };

typedef struct FbdRegion {
    int kind;
    uint32_t base;       /* guest address */
    uint32_t stride;     /* pixels per row */
    uint32_t fmt;        /* colour: GE format; depth: 3 for 8888, else 0; transfer: bytes per pixel */
    uint32_t need_w, need_h;   /* the extent the prefix's draws can write (scissor, transfer) */
    uint32_t width, rows;      /* the extent compared (fbd_finalize) */
} FbdRegion;

/* A buffer a draw can write that the tool does not compare, or compares only in part: the
 * result is then INCOMPLETE, never NO_DIFFERENCE. */
typedef struct FbdGap {
    int kind;
    uint32_t base, stride, need_w, need_h, width, rows;
    const char *reason;
} FbdGap;

typedef struct FbdRun {
    unsigned long limit;
    unsigned long seen;
    int stopped;
    uint32_t list_index;
    int have_last;
    unsigned long last_index;
    uint32_t last_op, last_cmd_addr, last_list_addr, last_list_index;
    GeState last_state;
    FbdRegion regions[FBD_MAX_REGIONS];
    int nregions;
    FbdGap gaps[FBD_MAX_GAPS];
    int ngaps;
    int gaps_more;   /* gaps past FBD_MAX_GAPS: counted, not listed */
    int blended;
} FbdRun;

typedef struct FbdShot {
    uint32_t *px[FBD_MAX_REGIONS];
} FbdShot;

typedef struct FbdRegionDiff {
    unsigned long pixels, rule_pixels;
    uint32_t max_diff, rule_max_diff;
    uint32_t x0, y0, x1, y1;
} FbdRegionDiff;

typedef struct FbdDiff {
    unsigned long pixels, rule_pixels;
    FbdRegionDiff region[FBD_MAX_REGIONS];
} FbdDiff;

/* The draw that is running, for the test-only mutant hooks below. */
static unsigned long s_fbd_current = (unsigned long)-1;

static uint32_t fbd_bpp(const FbdRegion *r) {
    if (r->kind == FBD_KIND_DEPTH) return 2u;
    if (r->kind == FBD_KIND_XFER) return r->fmt;
    return r->fmt == 3u ? 4u : 2u;
}

static void fbd_gap(FbdRun *run, int kind, uint32_t base, uint32_t stride, uint32_t need_w,
                    uint32_t need_h, uint32_t width, uint32_t rows, const char *reason) {
    for (int i = 0; i < run->ngaps; i++) {
        const FbdGap *g = &run->gaps[i];
        if (g->kind == kind && g->base == base && g->stride == stride && g->reason == reason) return;
    }
    if (run->ngaps == FBD_MAX_GAPS) { run->gaps_more++; return; }
    FbdGap g = { kind, base, stride, need_w, need_h, width, rows, reason };
    run->gaps[run->ngaps++] = g;
}

/* Records that the running draw can write `need_w` x `need_h` pixels of a buffer. A region
 * grows to the largest extent any draw of the prefix reaches; fbd_finalize fixes what is
 * compared once the prefix has run. */
static void fbd_add_region(FbdRun *run, int kind, uint32_t base, uint32_t stride, uint32_t fmt,
                           uint32_t need_w, uint32_t need_h) {
    const uint32_t max_stride = kind == FBD_KIND_DEPTH ? FBD_DEPTH_STRIDE : FBD_MAX_SIDE;
    if (stride == 0u || stride > max_stride) {
        fbd_gap(run, kind, base, stride, need_w, need_h, 0u, 0u, "stride");
        return;
    }
    /* Writes past the stride land on the following rows. */
    if (need_w > stride) { need_h += (need_w - 1u) / stride; need_w = stride; }
    for (int i = 0; i < run->nregions; i++) {
        FbdRegion *r = &run->regions[i];
        if (r->kind == kind && r->base == base && r->stride == stride && r->fmt == fmt) {
            if (need_w > r->need_w) r->need_w = need_w;
            if (need_h > r->need_h) r->need_h = need_h;
            return;
        }
    }
    if (run->nregions == FBD_MAX_REGIONS) {
        fbd_gap(run, kind, base, stride, need_w, need_h, 0u, 0u, "region-limit");
        return;
    }
    FbdRegion r = { kind, base, stride, fmt, need_w, need_h, 0u, 0u };
    run->regions[run->nregions++] = r;
}

/* The compared extent of each region: all it needs, except depth past ge.c's 272 rows and rows
 * outside guest memory, each recorded as a gap. */
static void fbd_finalize(FbdRun *run) {
    for (int i = 0; i < run->nregions; i++) {
        FbdRegion *r = &run->regions[i];
        uint32_t rows = r->need_h;
        const char *reason = NULL;
        if (r->kind == FBD_KIND_DEPTH && rows > FBD_DEPTH_ROWS) { rows = FBD_DEPTH_ROWS; reason = "depth-rows"; }
        const uint32_t bpp = fbd_bpp(r);
        while (rows && !sr_inrange_n(r->base, ((rows - 1u) * r->stride + r->need_w) * bpp)) {
            rows--;
            reason = "memory";
        }
        r->width = r->need_w;
        r->rows = rows;
        if (reason) fbd_gap(run, r->kind, r->base, r->stride, r->need_w, r->need_h, r->width, rows, reason);
    }
}

/* The columns ge.c rasterizes on this target (ge.c's raster_columns): up to the stride's last
 * column, 512 at most. */
static uint32_t fbd_raster_w(const GeState *st) {
    const uint32_t stride = st->fbw ? st->fbw : 512u;
    return stride < 512u ? stride : 512u;   /* ge.c's raster_columns (#2193) */
}

/* The scissor's extent from the buffer's origin: the pixels a draw can write. */
static uint32_t fbd_extent(int last) {
    if (last < 0) return 1u;
    return (uint32_t)last + 1u > FBD_MAX_SIDE ? FBD_MAX_SIDE : (uint32_t)last + 1u;
}

static uint32_t fbd_depth_base(const GeState *st) {
    uint32_t base = st->zbp ? SR_PHYS(st->zbp) : SR_VRAM_CPU_BASE;
    return base < 0x00200000u ? base + SR_VRAM_CPU_BASE : base;
}

static int fbd_observer(void *ctx, unsigned long index, uint32_t op, uint32_t cmd_addr,
                        uint32_t list_addr) {
    FbdRun *run = (FbdRun *)ctx;
    if (index >= run->limit) { run->stopped = 1; return 1; }
    const GeState *st = ge_state_ptr();
    run->seen = index + 1u;
    run->have_last = 1;
    run->last_index = index;
    run->last_op = op;
    run->last_cmd_addr = cmd_addr;
    run->last_list_addr = list_addr;
    run->last_list_index = run->list_index;
    run->last_state = *st;
    s_fbd_current = index;
    if ((op >> 24) == 0xEAu) {   /* TRANSFERSTART: the destination rectangle's buffer */
        uint32_t dst = (st->xf_dst & 0xFFFFF0u) | ((st->xf_dstw & 0xFF0000u) << 8);
        dst = dst < 0x00200000u ? dst | SR_VRAM_CPU_BASE : dst;
        /* The rectangle as ge.c decodes it (TRANSFERDSTPOS, TRANSFERSIZE). */
        uint32_t need_w = (st->xf_dpos & 0x3FFu) + (st->xf_size & 0x3FFu) + 1u;
        uint32_t need_h = ((st->xf_dpos >> 10) & 0x3FFu) + ((st->xf_size >> 10) & 0x3FFu) + 1u;
        fbd_add_region(run, FBD_KIND_XFER, dst, st->xf_dstw & 0x7F8u, (op & 1u) ? 4u : 2u,
                       need_w, need_h);
        return 0;
    }
    /* Both renderers draw only inside the target's columns (fbd_raster_w: the stride, 512 at
     * most) and 272 rows, so that is what a draw can write. A scissor past 512 columns or 272
     * rows reaches pixels neither renderer has (their targets are 512x272) and whose PSP
     * result is unmeasured: a gap, not a difference. */
    const uint32_t raster_w = fbd_raster_w(st);
    /* ge.c's strides: FBW 0 draws at 512, ZBW 0 at FBW and then 512 (zbuf_stride). */
    const uint32_t color_stride = st->fbw ? st->fbw : 512u;
    const uint32_t depth_stride = st->zbw ? st->zbw : color_stride;
    const uint32_t color_base = ge_fb_addr_of(st);
    const uint32_t scis_w = fbd_extent(st->scis_x2), scis_h = fbd_extent(st->scis_y2);
    const uint32_t need_w = scis_w < raster_w ? scis_w : raster_w;
    const uint32_t need_h = scis_h < FBD_RASTER_H ? scis_h : FBD_RASTER_H;
    if (scis_w > FBD_RASTER_W || scis_h > FBD_RASTER_H)
        fbd_gap(run, FBD_KIND_COLOR, color_base, color_stride, scis_w, scis_h, need_w, need_h,
                "raster-bound");
    fbd_add_region(run, FBD_KIND_COLOR, color_base, color_stride, st->fbfmt & 3u, need_w, need_h);
    /* Depth only where the draw can write it (ge.c: the clear's depth bit, else the depth
     * test with writes on). */
    const int writes_depth = st->clear ? (st->clear_mode & 0x400u) != 0
                                       : st->ztest_enable && !st->zwrite_disable;
    if (writes_depth)
        /* over the depth buffer's columns: ge.c writes a column past zbw into a later row's
         * word (zbuf_write_px, PSP-GE-RASTER-004), so a draw on the last rows compared here can
         * also write words below them, which this region does not compare */
        fbd_add_region(run, FBD_KIND_DEPTH, fbd_depth_base(st), depth_stride, st->fbfmt == 3u ? 3u : 0u,
                       depth_stride < need_w ? depth_stride : need_w, need_h);
    if (st->blend_enable && !st->clear) run->blended = 1;
    return 0;
}

/* For depth, fmt identifies the picture layout. The words are always 16 bits. */
static uint32_t fbd_addr(const FbdRegion *r, uint32_t x, uint32_t y) {
    uint32_t addr = r->base + (y * r->stride + x) * fbd_bpp(r);
    return r->kind == FBD_KIND_DEPTH ? ge_zbuf_guest_address(addr, r->fmt == 3u) : addr;
}

/* A pixel as a guest access to its address sees it. Colour pixels and transfer rows reach
 * VRAM through SR_HOST and MEM_W in ge.c, which translate the 0x042-0x046 views into physical
 * VRAM, so they are read the same way (a naturally aligned pixel never straddles a swizzle
 * block). Depth is read as ge.c's depth accessors write it: SR_HOST_LINEAR on a surface
 * ge_zbuf_layout_valid kept inside the linear 0x040 view. */
static uint32_t fbd_load(const FbdRegion *r, uint32_t x, uint32_t y) {
    uint32_t addr = fbd_addr(r, x, y);
    if (!sr_inrange_n(addr, fbd_bpp(r))) return 0;
    const uint8_t *host = r->kind == FBD_KIND_DEPTH ? SR_HOST_LINEAR(addr) : SR_HOST(addr);
    if (fbd_bpp(r) == 4u) { uint32_t v; memcpy(&v, host, 4); return v; }
    uint16_t v; memcpy(&v, host, 2); return v;
}

static int fbd_snapshot(const FbdRun *regions, FbdShot *shot) {
    for (int i = 0; i < regions->nregions; i++) {
        const FbdRegion *r = &regions->regions[i];
        shot->px[i] = (uint32_t *)malloc((size_t)r->width * r->rows * sizeof(uint32_t));
        if (!shot->px[i]) return 0;
        for (uint32_t y = 0; y < r->rows; y++)
            for (uint32_t x = 0; x < r->width; x++)
                shot->px[i][y * r->width + x] = fbd_load(r, x, y);
    }
    return 1;
}

static void fbd_shot_free(FbdShot *shot) {
    for (int i = 0; i < FBD_MAX_REGIONS; i++) { free(shot->px[i]); shot->px[i] = NULL; }
}

/* Channel layout of a region's words: shift and width of up to four channels; the last
 * channel of a colour format with alpha is alpha (stencil). */
typedef struct FbdLayout { int n; int alpha; uint8_t shift[4], bits[4]; } FbdLayout;

static FbdLayout fbd_layout(const FbdRegion *r) {
    static const FbdLayout color[4] = {
        { 3, -1, { 0, 5, 11, 0 }, { 5, 6, 5, 0 } },
        { 4, 3, { 0, 5, 10, 15 }, { 5, 5, 5, 1 } },
        { 4, 3, { 0, 4, 8, 12 }, { 4, 4, 4, 4 } },
        { 4, 3, { 0, 8, 16, 24 }, { 8, 8, 8, 8 } },
    };
    if (r->kind == FBD_KIND_COLOR) return color[r->fmt & 3u];
    FbdLayout one = { 1, -1, { 0, 0, 0, 0 }, { (uint8_t)(fbd_bpp(r) * 8u), 0, 0, 0 } };
    return one;
}

/* Classifies one differing pixel: returns 1 when blend-2lsb covers it. *diff gets the
 * largest per-channel difference in the region's own units. */
static int fbd_classify(const FbdRegion *r, uint32_t a, uint32_t b, int blended, uint32_t *diff) {
    FbdLayout l = fbd_layout(r);
    int covered = blended && r->kind == FBD_KIND_COLOR;
    *diff = 0;
    for (int c = 0; c < l.n; c++) {
        uint32_t mask = l.bits[c] >= 32 ? 0xFFFFFFFFu : ((1u << l.bits[c]) - 1u);
        uint32_t ca = (a >> l.shift[c]) & mask, cb = (b >> l.shift[c]) & mask;
        uint32_t d = ca > cb ? ca - cb : cb - ca;
        if (d > *diff) *diff = d;
        if (c == l.alpha) { if (d) covered = 0; }
        else if (d > (l.bits[c] >= 8 ? 2u : 1u)) covered = 0;
    }
    return covered;
}

static void fbd_compare(const FbdRun *regions, const FbdShot *sw, const FbdShot *vk, FbdDiff *out) {
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < regions->nregions; i++) {
        const FbdRegion *r = &regions->regions[i];
        FbdRegionDiff *d = &out->region[i];
        d->x0 = d->y0 = UINT32_MAX;
        for (uint32_t y = 0; y < r->rows; y++) {
            for (uint32_t x = 0; x < r->width; x++) {
                uint32_t a = sw->px[i][y * r->width + x], b = vk->px[i][y * r->width + x];
                if (a == b) continue;
                uint32_t diff;
                if (fbd_classify(r, a, b, regions->blended, &diff)) {
                    d->rule_pixels++;
                    if (diff > d->rule_max_diff) d->rule_max_diff = diff;
                    continue;
                }
                d->pixels++;
                if (diff > d->max_diff) d->max_diff = diff;
                if (x < d->x0) d->x0 = x;
                if (y < d->y0) d->y0 = y;
                if (x > d->x1) d->x1 = x;
                if (y > d->y1) d->y1 = y;
            }
        }
        out->pixels += d->pixels;
        out->rule_pixels += d->rule_pixels;
    }
}

/* ge_capture_apply's depth destination. ge_zbuf_ptr() would first validate and reload the depth
 * layout the previous pass or repeat left in the live state, and refuse a valid fixture after one
 * that ends with a ZBW past 512 or ZBP bit 6. ge_replay_restore installs the fixture's own depth. */
static uint16_t *replay_apply_zbuf(void) {
    static uint16_t zbuf[GE_CAPTURE_ZBUF_WORDS];
    return zbuf;
}

/* ge.c counts the command words of the ge_run_list call that just returned; a run record
 * holds the count in 32 bits. */
extern unsigned long g_ge_list_commands;
static uint32_t replay_run_commands(void) {
    const uint64_t commands = g_ge_list_commands;
    return commands > UINT32_MAX ? UINT32_MAX : (uint32_t)commands;
}

/* Run `index` of the fixture, stopped where the captured run stopped (#3476): a list the guest
 * left at its stall address, or one the scheduler stopped at the frame's end, has only stale
 * words past that address. The stall address is set to the address the captured run returned;
 * a run the capture saw reach its END runs under the stall address it had. No stall address
 * is moved here to get a list past its stop.
 *
 * --ge-thread (#4276) hands the run to the GE thread and takes it back when it has stopped, so
 * the renderer records and submits on one thread and is reset, read back and shut down on
 * another, as in a run with SR_GE_THREAD=1. Pictures, stops and counts must not change. */
static int s_replay_on_thread;
static uint32_t replay_run(const GeCaptureFixture *fixture, uint32_t index) {
    const GeCaptureRun *run = &fixture->runs[index];
    if (s_replay_on_thread) {
        const GeThreadList list = {
            .pc = fixture->list_addrs[index],
            .resume = (run->flags & GE_CAPTURE_RUN_RESUME) != 0,
            .signal_stacks = g_ge_signal_stack_limit,
            .signal = g_ge_signal_state,
            .first = { .stall = run->end_addr ? run->end_addr : run->stall_addr },
        };
        GeThreadResult result;
        ge_thread_open(&list);
        ge_thread_take(&result);
        return result.run.next;
    }
    g_ge_stall_addr = run->end_addr ? run->end_addr : run->stall_addr;
    uint32_t next = ge_run_list(fixture->list_addrs[index],
                                (run->flags & GE_CAPTURE_RUN_RESUME) != 0);
    g_ge_stall_addr = 0;
    return next;
}

/* Whether the run just replayed did what the captured one did: the same stop and the same
 * count of command words. A run with nothing recorded (a version 2 fixture, or a capture
 * written without run notes) must reach its list's END, as before. Names the difference. */
static int replay_run_matches(const GeCaptureFixture *fixture, uint32_t index, uint32_t next) {
    const GeCaptureRun *run = &fixture->runs[index];
    if (!(run->flags & GE_CAPTURE_RUN_ENDED)) {
        if (next == 0) return 1;
        fprintf(stderr, "ge_replay: list %u did not terminate\n", index);
        return 0;
    }
    const uint32_t commands = replay_run_commands();
    if (next == run->end_addr && commands == run->commands) return 1;
    fprintf(stderr, "GE_REPLAY_RUN_MISMATCH: list %u stopped at 0x%08x after %u commands; the captured run "
                    "stopped at 0x%08x after %u\n",
            index, next, commands, run->end_addr, run->commands);
    return 0;
}

/* The lists the capture ends with stopped short of their END: nothing in the capture moved
 * their stall address again (or went on with a run the scheduler stopped), so the replay
 * leaves them there too. One line names each; the GE queue holds 64 lists. */
#define REPLAY_MAX_STOPPED 64u
static void replay_report_stopped(const GeCaptureFixture *fixture) {
    uint32_t stopped[REPLAY_MAX_STOPPED];
    uint32_t count = 0, more = 0;
    for (uint32_t i = 0; i < fixture->list_count; i++) {
        const GeCaptureRun *run = &fixture->runs[i];
        if (run->flags & GE_CAPTURE_RUN_RESUME) {
            /* this run goes on with the newest list stopped at its address */
            for (uint32_t k = count; k-- > 0u;) {
                if (((fixture->runs[stopped[k]].end_addr ^ fixture->list_addrs[i]) & 0x0FFFFFFFu) != 0)
                    continue;
                memmove(&stopped[k], &stopped[k + 1u], (count - k - 1u) * sizeof(stopped[0]));
                count--;
                break;
            }
        }
        if (!(run->flags & GE_CAPTURE_RUN_ENDED) || !run->end_addr) continue;
        if (count < REPLAY_MAX_STOPPED) stopped[count++] = i; else more++;
    }
    for (uint32_t k = 0; k < count; k++) {
        const GeCaptureRun *run = &fixture->runs[stopped[k]];
        const int at_stall = run->stall_addr &&
                             ((run->stall_addr ^ run->end_addr) & 0x0FFFFFFFu) == 0;
        printf("GE_REPLAY_STALLED list=%u start=0x%08x addr=0x%08x stall=0x%08x reason=%s\n",
               stopped[k], fixture->list_addrs[stopped[k]], run->end_addr, run->stall_addr,
               at_stall ? "stall-address-not-moved" : "run-stopped-at-capture-end");
    }
    if (more) printf("GE_REPLAY_STALLED more=%u\n", more);
}

/* One renderer, one prefix. hooks NULL is ge.c's software rasterizer. `regions` NULL records
 * the prefix's buffers into run; otherwise the snapshot covers those regions. */
static int fbd_pass(const GeCaptureFixture *fixture, const GeGpuHooks *hooks, unsigned long limit,
                    FbdRun *run, const FbdRun *regions, FbdShot *shot) {
    ge_set_gpu_hooks(hooks);
    if (hooks && !gegpu_replay_reset()) return 0;
    memset(run, 0, sizeof(*run));
    run->limit = limit;
    if (!ge_capture_apply(fixture, ge_state_ptr(), replay_apply_zbuf())) return 0;
    ge_replay_restore(&fixture->initial_state, fixture->initial_zbuf);
    ge_set_draw_observer(fbd_observer, run);
    int ok = 1;
    for (uint32_t list = 0; ok && list < fixture->list_count; list++) {
        run->list_index = list;
        uint32_t next = replay_run(fixture, list);
        if (run->stopped) break;
        if (!replay_run_matches(fixture, list, next)) ok = 0;
    }
    ge_set_draw_observer(NULL, NULL);
    s_fbd_current = (unsigned long)-1;
    if (ok && !regions) fbd_finalize(run);
    if (ok && hooks && !gegpu_capture_materialize()) ok = 0;
    if (ok && !ge_zbuf_materialize_current()) ok = 0;
    if (ok) ok = fbd_snapshot(regions ? regions : run, shot);
    return ok;
}

/* Evaluates prefix `limit`: software, then Vulkan. Returns -1 on a replay failure, else the
 * count of differing pixels no rule covers. */
static long fbd_eval(const GeCaptureFixture *fixture, const GeGpuHooks *vk_hooks,
                     unsigned long limit, FbdRun *sw_run, FbdShot *sw, FbdShot *vk, FbdDiff *diff) {
    static FbdRun vk_run;
    fbd_shot_free(sw);
    fbd_shot_free(vk);
    if (!fbd_pass(fixture, NULL, limit, sw_run, NULL, sw)) return -1;
    if (!fbd_pass(fixture, vk_hooks, limit, &vk_run, sw_run, vk)) return -1;
    if (vk_run.seen != sw_run->seen) {
        fprintf(stderr, "ge_replay: the renderers ran %lu and %lu draws of prefix %lu\n",
                sw_run->seen, vk_run.seen, limit);
        return -1;
    }
    fbd_compare(sw_run, sw, vk, diff);
    return diff->pixels > (unsigned long)LONG_MAX ? LONG_MAX : (long)diff->pixels;
}

static const char *fbd_cmd_name(uint32_t op) {
    switch (op >> 24) {
        case 0x04: return "PRIM";
        case 0x05: return "BEZIER";
        case 0x06: return "SPLINE";
        case 0xF7: return "VAP";
        case 0xEA: return "TRANSFERSTART";
        default: return "OTHER";
    }
}

static const char *fbd_kind_name(int kind) {
    return kind == FBD_KIND_COLOR ? "color" : kind == FBD_KIND_DEPTH ? "depth" : "transfer";
}

/* An 8-bit RGB view of one word, for the crops. */
static void fbd_rgb(const FbdRegion *r, uint32_t raw, unsigned char rgb[3]) {
    if (r->kind == FBD_KIND_COLOR) { unpack(raw, r->fmt, rgb); return; }
    unsigned char v = (unsigned char)(fbd_bpp(r) == 4u ? raw >> 24 : raw >> 8);
    rgb[0] = rgb[1] = rgb[2] = v;
}

static int fbd_write_crop(const char *path, const FbdRegion *r, const uint32_t *a,
                          const uint32_t *b, int mode, uint32_t x0, uint32_t y0,
                          uint32_t x1, uint32_t y1) {
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    int ok = fprintf(file, "P6\n%u %u\n255\n", x1 - x0 + 1u, y1 - y0 + 1u) > 0;
    for (uint32_t y = y0; ok && y <= y1; y++) {
        for (uint32_t x = x0; ok && x <= x1; x++) {
            unsigned char rgb[3];
            uint32_t va = a[y * r->width + x], vb = b[y * r->width + x];
            if (mode == 0) fbd_rgb(r, va, rgb);
            else if (mode == 1) fbd_rgb(r, vb, rgb);
            else {   /* differing pixels white, equal ones a dim copy of the software image */
                fbd_rgb(r, va, rgb);
                for (int c = 0; c < 3; c++) rgb[c] = va == vb ? (unsigned char)(rgb[c] / 4) : 255;
            }
            ok = fwrite(rgb, 1, 3, file) == 3;
        }
    }
    if (fclose(file) != 0) ok = 0;
    return ok;
}

static void fbd_print_regions(const FbdRun *run, const FbdDiff *diff) {
    for (int i = 0; i < run->nregions; i++) {
        const FbdRegion *r = &run->regions[i];
        const FbdRegionDiff *d = &diff->region[i];
        if (!d->pixels && !d->rule_pixels) continue;
        printf("GE_FBD_REGION kind=%s base=0x%08x stride=%u fmt=%u pixels=%lu max_diff=%u",
               fbd_kind_name(r->kind), r->base, r->stride, r->fmt, d->pixels, d->max_diff);
        if (d->pixels) printf(" bbox=%u,%u,%u,%u", d->x0, d->y0, d->x1, d->y1);
        if (d->rule_pixels) printf(" rule=blend-2lsb rule_pixels=%lu rule_max_diff=%u",
                                   d->rule_pixels, d->rule_max_diff);
        putchar('\n');
    }
    if (diff->rule_pixels)
        printf("GE_FBD_RULE rule=blend-2lsb pixels=%lu source=src/rt/gpu_sdl3vk/README.md\n",
               diff->rule_pixels);
}

static void fbd_print_gaps(const FbdRun *run) {
    for (int i = 0; i < run->ngaps; i++) {
        const FbdGap *g = &run->gaps[i];
        printf("GE_FBD_UNCOMPARED kind=%s base=0x%08x stride=%u need=%ux%u compared=%ux%u reason=%s\n",
               fbd_kind_name(g->kind), g->base, g->stride, g->need_w, g->need_h, g->width, g->rows,
               g->reason);
    }
    if (run->gaps_more) printf("GE_FBD_UNCOMPARED more=%d\n", run->gaps_more);
}

static void fbd_print_draw(const FbdRun *run) {
    const GeState *st = &run->last_state;
    uint32_t op = run->last_op;
    printf("GE_FBD_DRAW index=%lu command=%s op=0x%08x list=%u list_addr=0x%08x cmd_addr=0x%08x "
           "list_offset=0x%x",
           run->last_index, fbd_cmd_name(op), op, run->last_list_index, run->last_list_addr,
           run->last_cmd_addr, run->last_cmd_addr - run->last_list_addr);
    if ((op >> 24) == 0x04u) printf(" prim=%u count=%u", (op >> 16) & 7u, op & 0xFFFFu);
    printf(" vtype=0x%06x through=%u clear=%d clear_mode=0x%x fbp=0x%08x fbw=%u fbfmt=%u "
           "zbp=0x%08x zbw=%u tex=%d tex_fmt=%u tex_addr=0x%08x tex_func=0x%x "
           "blend=%d blend_mode=0x%06x fixa=0x%06x fixb=0x%06x "
           "ztest=%d zfunc=%u zwrite_disable=%d atest=%d atest_word=0x%06x "
           "stencil=%d stencil_test=0x%06x stencil_op=0x%06x dither=%d logic_op=%d "
           "mask_rgb=0x%06x mask_alpha=0x%02x\n",
           st->vtype, (st->vtype >> 23) & 1u, st->clear, st->clear_mode, ge_fb_addr_of(st), st->fbw,
           st->fbfmt, st->zbp, st->zbw, st->tex_enable, st->tex_fmt, st->tex_addr, st->tex_func,
           st->blend_enable, st->blend_mode, st->blend_fixa, st->blend_fixb,
           st->ztest_enable, st->ztest, st->zwrite_disable, st->atest_enable, st->atest,
           st->stencil_enable, st->stencil_test, st->stencil_op, st->dither_enable,
           st->logic_op_enable, st->mask_rgb, (unsigned)st->mask_alpha & 0xFFu);
}

/* Crops of the region with the most uncovered pixels: software, Vulkan and a difference map,
 * written as <prefix>.software.ppm, .vulkan.ppm and .diff.ppm. */
static void fbd_write_crops(const char *prefix, const FbdRun *run, const FbdShot *sw,
                            const FbdShot *vk, const FbdDiff *diff) {
    int best = -1;
    for (int i = 0; i < run->nregions; i++)
        if (diff->region[i].pixels &&
            (best < 0 || diff->region[i].pixels > diff->region[best].pixels))
            best = i;
    if (best < 0) return;
    const FbdRegion *r = &run->regions[best];
    const FbdRegionDiff *d = &diff->region[best];
    uint32_t x0 = d->x0 > 8u ? d->x0 - 8u : 0u, y0 = d->y0 > 8u ? d->y0 - 8u : 0u;
    uint32_t x1 = d->x1 + 8u < r->width ? d->x1 + 8u : r->width - 1u;
    uint32_t y1 = d->y1 + 8u < r->rows ? d->y1 + 8u : r->rows - 1u;
    static const char *names[3] = { "software", "vulkan", "diff" };
    for (int mode = 0; mode < 3; mode++) {
        char path[1024];
        snprintf(path, sizeof path, "%s.%s.ppm", prefix, names[mode]);
        if (fbd_write_crop(path, r, sw->px[best], vk->px[best], mode, x0, y0, x1, y1))
            printf("GE_FBD_CROP image=%s region=%s base=0x%08x rect=%u,%u,%u,%u path=%s\n",
                   names[mode], fbd_kind_name(r->kind), r->base, x0, y0, x1, y1, path);
        else
            fprintf(stderr, "ge_replay: could not write %s\n", path);
    }
}

#ifdef SR_GE_FBD_MUTANT
/* Test-only executed mutants for --first-bad-draw (make ge-first-bad-draw-selftest): the
 * Vulkan backend draws one draw with a changed state, so the renderers differ from that draw
 * on and the tool must name it. 1 = a blend the draw does not have (FIX 0x808080 on each
 * side), 2 = depth writes off. */
#ifndef SR_GE_FBD_MUTANT_DRAW
#define SR_GE_FBD_MUTANT_DRAW 3
#endif
static const GeGpuHooks *s_mut_real;
static GeGpuHooks s_mut_hooks;
static int s_mut_blend, s_mut_zwrite;
static uint32_t s_mut_mode, s_mut_fixa, s_mut_fixb;

static int mut_begin(void) {
    if (s_fbd_current != (unsigned long)SR_GE_FBD_MUTANT_DRAW) return 0;
    GeState *st = ge_state_ptr();
    s_mut_blend = st->blend_enable; s_mut_mode = st->blend_mode;
    s_mut_fixa = st->blend_fixa; s_mut_fixb = st->blend_fixb; s_mut_zwrite = st->zwrite_disable;
#if SR_GE_FBD_MUTANT == 1
    st->blend_enable = 1;
    st->blend_mode = 10u | (10u << 4);
    st->blend_fixa = st->blend_fixb = 0x808080u;
#elif SR_GE_FBD_MUTANT == 2
    st->zwrite_disable = 1;
#else
#error unknown SR_GE_FBD_MUTANT
#endif
    ge_state_note_external_write();
    return 1;
}

static void mut_end(int on) {
    if (!on) return;
    GeState *st = ge_state_ptr();
    st->blend_enable = s_mut_blend; st->blend_mode = s_mut_mode;
    st->blend_fixa = s_mut_fixa; st->blend_fixb = s_mut_fixb; st->zwrite_disable = s_mut_zwrite;
    ge_state_note_external_write();
}

static int mut_tri(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    int on = mut_begin(); int r = s_mut_real->tri(a, b, c, persp); mut_end(on); return r;
}
static int mut_sprite(const GeVtx *p0, const GeVtx *p1, int persp) {
    int on = mut_begin(); int r = s_mut_real->sprite(p0, p1, persp); mut_end(on); return r;
}
static int mut_tnl_prim(const struct GeTnlPrim *p) {
    int on = mut_begin(); int r = s_mut_real->tnl_prim(p); mut_end(on); return r;
}

static const GeGpuHooks *fbd_vulkan_hooks(void) {
    s_mut_real = REPLAY_RENDERER_HOOKS();
    if (!s_mut_real) return NULL;
    s_mut_hooks = *s_mut_real;
    if (s_mut_hooks.tri) s_mut_hooks.tri = mut_tri;
    if (s_mut_hooks.sprite) s_mut_hooks.sprite = mut_sprite;
    if (s_mut_hooks.tnl_prim) s_mut_hooks.tnl_prim = mut_tnl_prim;
    printf("GE_FBD_MUTANT mutant=%d draw=%d\n", SR_GE_FBD_MUTANT, SR_GE_FBD_MUTANT_DRAW);
    return &s_mut_hooks;
}
#else
static const GeGpuHooks *fbd_vulkan_hooks(void) { return REPLAY_RENDERER_HOOKS(); }
#endif

/* Returns 0 for NO_DIFFERENCE or RULE_ONLY, 1 for a first bad draw (or INITIAL_STATE), 3 when
 * a replay fails, 5 for INCOMPLETE (a buffer a draw can write was not compared in full, so no
 * answer is given) and 6 for NO_DRAWS (the capture has nothing to compare). */
static int fbd_run(const GeCaptureFixture *fixture, const char *mode, const char *report) {
    const GeGpuHooks *vk_hooks = fbd_vulkan_hooks();
    if (!vk_hooks) {
        fprintf(stderr, "ge_replay: the Vulkan backend registered no hooks\n");
        return 3;
    }
    static FbdRun sw_run, bad_run;
    static FbdShot sw, vk, bad_sw, bad_vk;
    static FbdDiff diff, bad_diff;
    /* The whole frame first: its draw count, and the answer when nothing differs. */
    long full = fbd_eval(fixture, vk_hooks, (unsigned long)-1, &sw_run, &sw, &vk, &diff);
    if (full < 0) return 3;
    unsigned long draws = sw_run.seen;
    if (draws == 0) {
        printf("GE_FIRST_BAD_DRAW result=NO_DRAWS draws=0\n");
        return 6;
    }
    /* Every prefix's buffers and extents are within the whole frame's, so a complete frame
     * means complete prefixes. */
    if (sw_run.ngaps) {
        printf("GE_FIRST_BAD_DRAW result=INCOMPLETE draws=%lu regions=%d uncompared=%d pixels=%lu\n",
               draws, sw_run.nregions, sw_run.ngaps + sw_run.gaps_more, diff.pixels);
        fbd_print_gaps(&sw_run);
        fbd_print_regions(&sw_run, &diff);
        return 5;
    }
    int linear = strcmp(mode, "linear") == 0 ||
                 (strcmp(mode, "auto") == 0 && draws <= FBD_AUTO_LINEAR_MAX);
    const char *ran = linear ? "linear" : "bisect";
    unsigned long first_bad = (unsigned long)-1;   /* the smallest bad prefix length */
    unsigned long prefixes = 1;
    if (linear) {
        for (unsigned long n = 0; n <= draws; n++) {
            long bad = full;
            if (n != draws) {
                bad = fbd_eval(fixture, vk_hooks, n, &bad_run, &bad_sw, &bad_vk, &bad_diff);
                prefixes++;
            }
            if (bad < 0) return 3;
            if (bad > 0) { first_bad = n; break; }
        }
    } else if (full > 0) {
        unsigned long lo = 0, hi = draws;   /* prefix hi is bad; prefix lo is good once checked */
        long bad0 = fbd_eval(fixture, vk_hooks, 0, &bad_run, &bad_sw, &bad_vk, &bad_diff);
        prefixes++;
        if (bad0 < 0) return 3;
        if (bad0 > 0) hi = 0;
        while (hi > lo + 1u) {
            unsigned long mid = lo + (hi - lo) / 2u;
            long bad = fbd_eval(fixture, vk_hooks, mid, &bad_run, &bad_sw, &bad_vk, &bad_diff);
            prefixes++;
            if (bad < 0) return 3;
            if (bad > 0) hi = mid; else lo = mid;
        }
        first_bad = hi;
    }
    if (first_bad == (unsigned long)-1) {
        printf("GE_FIRST_BAD_DRAW result=%s draws=%lu mode=%s prefixes=%lu rule_pixels=%lu\n",
               diff.rule_pixels ? "RULE_ONLY" : "NO_DIFFERENCE", draws, ran, prefixes,
               diff.rule_pixels);
        fbd_print_regions(&sw_run, &diff);
        return 0;
    }
    /* The bad prefix's own replay, for the report and the crops. */
    FbdRun *run = &sw_run;
    FbdShot *a = &sw, *b = &vk;
    FbdDiff *d = &diff;
    if (first_bad != draws) {
        if (fbd_eval(fixture, vk_hooks, first_bad, &bad_run, &bad_sw, &bad_vk, &bad_diff) <= 0) {
            fprintf(stderr, "ge_replay: prefix %lu did not reproduce its difference\n", first_bad);
            return 3;
        }
        run = &bad_run; a = &bad_sw; b = &bad_vk; d = &bad_diff;
    }
    if (first_bad == 0) {
        printf("GE_FIRST_BAD_DRAW result=INITIAL_STATE draws=%lu mode=%s prefixes=%lu pixels=%lu\n",
               draws, ran, prefixes, d->pixels);
    } else {
        printf("GE_FIRST_BAD_DRAW result=FIRST_BAD_DRAW index=%lu draws=%lu mode=%s prefixes=%lu "
               "pixels=%lu rule_pixels=%lu\n",
               first_bad - 1u, draws, ran, prefixes, d->pixels, d->rule_pixels);
        fbd_print_draw(run);
    }
    if (!linear)
        printf("GE_FBD_NOTE bisect assumes a difference persists to the end of the frame; "
               "--mode linear checks every prefix\n");
    fbd_print_regions(run, d);
    fbd_write_crops(report, run, a, b, d);
    return 1;
}

/* The comparison rules on hand-made pixels, without a GPU (make ge-first-bad-draw-selftest). */
static int fbd_self_check(void) {
    int fails = 0;
    FbdRegion c8888 = { FBD_KIND_COLOR, 0, 512, 3, 480, 272, 480, 272 };
    FbdRegion c5650 = { FBD_KIND_COLOR, 0, 512, 0, 480, 272, 480, 272 };
    FbdRegion depth = { FBD_KIND_DEPTH, 0, 512, 0, 480, 272, 480, 272 };
    uint32_t diff;
#define FBD_EXPECT(cond, what) \
    do { if (!(cond)) { fails++; fprintf(stderr, "FAIL %s\n", what); } } while (0)
    FBD_EXPECT(fbd_addr(&depth, 16, 0) == 0x2060u, "16-bit picture depth (PSP-GE-DEPTHMAP-001)");
    FBD_EXPECT(fbd_classify(&c8888, 0xFF102030u, 0xFF121E31u, 1, &diff) == 1 && diff == 2,
               "8888: 2 LSB per channel after a blended draw is blend-2lsb");
    FBD_EXPECT(fbd_classify(&c8888, 0xFF102030u, 0xFF132030u, 1, &diff) == 0 && diff == 3,
               "8888: 3 LSB is a difference");
    FBD_EXPECT(fbd_classify(&c8888, 0xFF102030u, 0xFF121E31u, 0, &diff) == 0,
               "8888: without a blended draw no rule applies");
    FBD_EXPECT(fbd_classify(&c8888, 0xFF102030u, 0xFE102030u, 1, &diff) == 0 && diff == 1,
               "8888: an alpha (stencil) difference is never covered");
    FBD_EXPECT(fbd_classify(&c5650, 0x0001u, 0x0000u, 1, &diff) == 1,
               "5650: 1 LSB of a 5-bit channel is blend-2lsb");
    FBD_EXPECT(fbd_classify(&c5650, 0x0002u, 0x0000u, 1, &diff) == 0 && diff == 2,
               "5650: 2 LSB of a 5-bit channel is a difference");
    FBD_EXPECT(fbd_classify(&depth, 0x1000u, 0x1001u, 1, &diff) == 0 && diff == 1,
               "depth: any difference counts");

    /* --repeat takes a whole decimal count and nothing else. */
    unsigned long count = 0;
    FBD_EXPECT(replay_parse_count("5", &count) && count == 5ul, "--repeat 5 is 5");
    FBD_EXPECT(!replay_parse_count("5x", &count), "--repeat 5x is refused, not run 5 times");
    FBD_EXPECT(!replay_parse_count("1e6", &count), "--repeat 1e6 is refused, not run once");
    FBD_EXPECT(!replay_parse_count("", &count), "an empty --repeat is refused");
    FBD_EXPECT(!replay_parse_count("-1", &count), "a negative --repeat is refused");
    FBD_EXPECT(!replay_parse_count("99999999999999999999999", &count),
               "a --repeat past unsigned long is refused");

    /* The cells below run on a guest arena, as a replay does. */
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) { fprintf(stderr, "FAIL no guest arena for the self-check\n"); return 1; }
    g_mem = arena + 0x08000000u;
    static uint16_t zbuf[GE_CAPTURE_ZBUF_WORDS];

    /* The regions a draw records are the buffers ge.c draws to: the colour target as
     * ge_fb_addr_of folds it (a main-RAM target kept, a VRAM mirror view folded), and FBW 0 or
     * ZBW 0 at the 512 (colour) and FBW-then-512 (depth) strides ge.c falls back to. */
    static const struct { uint32_t fbp, fbw, zbw, color_base, color_stride, depth_stride, depth_w; }
        draws[] = {
        /* render-to-RAM */
        { SR_RAM_BASE + 0x00800000u, 480u, 480u, SR_RAM_BASE + 0x00800000u, 480u, 480u, 480u },
        { 0x04600000u, 480u, 480u, 0x04000000u, 480u, 480u, 480u },   /* a mirror view */
        { 0x00044000u, 480u, 480u, 0x04044000u, 480u, 480u, 480u },   /* a 2 MiB-local offset */
        { 0x04000000u, 0u, 0u, 0x04000000u, 512u, 512u, 480u },       /* FBW 0, ZBW 0 */
        { 0x04000000u, 256u, 0u, 0x04000000u, 256u, 256u, 256u },     /* ZBW 0 under FBW 256 */
    };
    for (size_t i = 0; i < sizeof draws / sizeof draws[0]; i++) {
        static FbdRun run;
        GeState st;
        memset(&st, 0, sizeof st);
        st.fbp = draws[i].fbp;
        st.fbw = draws[i].fbw;
        st.zbw = draws[i].zbw;
        st.fbfmt = 3u;
        st.scis_x2 = 479;
        st.scis_y2 = 271;
        st.ztest_enable = 1;
        ge_replay_restore(&st, zbuf);
        memset(&run, 0, sizeof run);
        run.limit = 1;
        char what[128];
        snprintf(what, sizeof what, "draw cell %u: fbp 0x%08x fbw %u zbw %u", (unsigned)i,
                 draws[i].fbp, draws[i].fbw, draws[i].zbw);
        FBD_EXPECT(fbd_observer(&run, 0, 0x04000000u, 0u, 0u) == 0 && run.ngaps == 0 &&
                   run.nregions == 2 && run.regions[0].kind == FBD_KIND_COLOR &&
                   run.regions[0].base == draws[i].color_base &&
                   run.regions[0].base == ge_fb_addr_of(&st) &&
                   run.regions[0].stride == draws[i].color_stride &&
                   run.regions[1].kind == FBD_KIND_DEPTH &&
                   run.regions[1].stride == draws[i].depth_stride &&
                   fbd_addr(&run.regions[1], 16, 0) == 0x04002000u &&   /* PSP-GE-DEPTHMAP-001 */
                   run.regions[1].need_w == draws[i].depth_w, what);
        s_fbd_current = (unsigned long)-1;
    }

    /* A compared pixel is the one a guest access to its address reaches: a transfer into the
     * linear 0x044 view and a colour row that runs into the swizzled 0x042 view both land in
     * physical VRAM, where ge.c's SR_HOST and MEM_W stores put them. */
    const uint32_t xfer_px = 0x11223344u, color_px = 0x55667788u;
    memcpy(SR_HOST(0x04400010u), &xfer_px, 4);
    memcpy(SR_HOST(0x04200700u), &color_px, 4);
    FbdRegion xfer = { FBD_KIND_XFER, 0x04400000u, 512u, 4u, 8u, 1u, 8u, 1u };
    FbdRegion edge = { FBD_KIND_COLOR, 0x041FFF00u, 512u, 3u, 8u, 2u, 8u, 2u };
    FBD_EXPECT(fbd_load(&xfer, 4u, 0u) == xfer_px, "a transfer through the 0x044 view is read where it landed");
    FBD_EXPECT(fbd_load(&edge, 0u, 1u) == color_px, "a colour row past 0x04200000 is read where it landed");

    /* Each pass applies the fixture whatever depth layout the pass before it left: a ZBW past
     * 512 or a ZBP with bit 6 set, which ge.c refuses to draw with, is not the fixture's. */
    GeCaptureFixture fixture;
    memset(&fixture, 0, sizeof fixture);
    fixture.initial_zbuf = (uint16_t *)calloc(GE_CAPTURE_ZBUF_WORDS, sizeof(uint16_t));
    fixture.initial_vram = (uint8_t *)calloc(GE_CAPTURE_VRAM_SIZE, 1);
    static const struct { uint32_t zbp, zbw; } prev[] = { { 0x04000000u, 1024u }, { 0x04000040u, 512u } };
    for (size_t i = 0; fixture.initial_zbuf && fixture.initial_vram && i < 2; i++) {
        static FbdRun run;
        FbdShot shot;
        memset(&shot, 0, sizeof shot);
        GeState st;
        memset(&st, 0, sizeof st);
        st.zbp = prev[i].zbp;
        st.zbw = prev[i].zbw;
        ge_replay_restore(&st, zbuf);
        FBD_EXPECT(fbd_pass(&fixture, NULL, 1ul, &run, NULL, &shot),
                   i == 0 ? "a pass after one that left ZBW 1024 applies the fixture"
                          : "a pass after one that left ZBP bit 6 applies the fixture");
        fbd_shot_free(&shot);
    }
    FBD_EXPECT(fixture.initial_zbuf && fixture.initial_vram, "fixture buffers");
    free(fixture.initial_zbuf);
    free(fixture.initial_vram);
    g_mem = NULL;
    free(arena);
#undef FBD_EXPECT
    if (fails) return 1;
    puts("ge first-bad-draw self-check: OK");
    return 0;
}

/* Synthetic captures for the selftest, generated bytes only, each one through-mode list.
 * - "basic": an 8888 target with depth, a clear and five opaque sprites. Draw 3 is the
 *   mutants' draw, and draw 4 covers part of it.
 * - "overlap": a 5650 target, a clear, then ONE PRIM of two overlapping 50% alpha blends
 *   (draw 1). ge.c blends the second sprite over the first; a backend that blends every
 *   primitive of a batch against one pre-batch copy of the target does not (#2109).
 * - "wide": a 512-wide scissor on a 512-stride target and four draws; draw 3, the mutants'
 *   draw, lies right of x 480, in the stride's columns ge.c rasterizes too (#2193).
 * - "past": "wide" with the scissor to x 600, past the 512-pixel stride, where ge.c does not
 *   rasterize.
 * - "narrow": "wide"'s draws on a 256-stride target under a 480-pixel scissor. Both renderers
 *   stop at the stride (#2193), so draw 2 is cut at x 255 and draw 3 draws nothing; a column
 *   past the stride would land on the next row.
 * - "empty": a list with no draw.
 * - "many": 33 colour targets, one sprite each: one more than the tool compares.
 * - "deep": one sprite into a target of stride 1088, past the widest the tool compares.
 * - "stall" (#3476): a list the guest streams through its stall address, captured the way the
 *   runtime captures a frame (SR_GE_CAPTURE_FRAME, ge_set_frame) instead of assembled here.
 *   Run 0 stops at the first stall address, after the clear and one sprite, in front of stale
 *   words. The guest then writes two more sprites there and moves the stall address past them,
 *   and run 1 goes on to it. Nothing moves it again: the frame ends with the list stalled in
 *   front of stale words (a 384-vertex draw from outside guest memory, a command the GE does
 *   not handle, and no END). <path>.live.ppm is the frame the live GE drew. */
enum { FBD_STALL_FIRST = 5, FBD_STALL_SECOND = 7 };   /* tail words before each stall address */
static void fbd_put32(uint32_t addr, uint32_t value) { memcpy(SR_HOST_LINEAR(addr), &value, 4); }
static void fbd_putf(uint32_t addr, float value) { memcpy(SR_HOST_LINEAR(addr), &value, 4); }

typedef struct FbdSprite { float x0, y0, x1, y1, z; uint32_t abgr; } FbdSprite;

void ge_set_frame(uint32_t frame);   /* ge.c: the frame boundary that begins and ends a capture */

static int replay_setenv(const char *name, const char *value) {
#ifdef _WIN32
    return _putenv_s(name, value) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

/* Words a list never reaches when its stall address is honoured. */
static void fbd_put_stale(uint32_t addr) {
    fbd_put32(addr, 0x10000000u | (0x0Fu << 16));               /* BASE 0x0F000000 ... */
    fbd_put32(addr + 4u, 0x01000000u);                          /* ... VADDR outside guest memory */
    fbd_put32(addr + 8u, (0x04u << 24) | (6u << 16) | 384u);    /* a 384-vertex sprite PRIM */
    fbd_put32(addr + 12u, 0xFD000000u);                         /* no GE command */
}

/* The "stall" capture's live frame: the head and `tail` are in guest memory up to the first
 * stall address. Returns 1 once the runtime's own capture has written `path`. */
static int fbd_capture_stalled(const char *path, uint32_t list, unsigned nhead,
                               const uint32_t *tail) {
    const uint32_t first = list + (nhead + FBD_STALL_FIRST) * 4u;
    const uint32_t second = list + (nhead + FBD_STALL_SECOND) * 4u;
    fbd_put_stale(first);
    ge_set_frame(1);                                            /* the armed frame begins */
    g_ge_stall_addr = first;
    uint32_t stop = ge_run_list(list, 0);
    const unsigned long ran0 = g_ge_list_commands;
    if (stop != first) return 0;
    for (unsigned i = FBD_STALL_FIRST; i < FBD_STALL_SECOND; i++)   /* the guest streams on */
        fbd_put32(list + (nhead + i) * 4u, tail[i]);
    fbd_put_stale(second);
    g_ge_stall_addr = second;                                   /* sceGeListUpdateStallAddr */
    stop = ge_run_list(first, 1);
    const unsigned long ran1 = g_ge_list_commands;
    g_ge_stall_addr = 0;
    if (stop != second) return 0;
    ge_set_frame(2);                    /* the frame ends with the list stalled; ge.c writes it */
    char live[1024];
    if (ge_capture_active() || snprintf(live, sizeof live, "%s.live.ppm", path) >= (int)sizeof live ||
        !write_ppm(live, ge_state_ptr()))
        return 0;
    FILE *written = fopen(path, "rb");
    if (!written) return 0;
    fclose(written);
    printf("GE_REPLAY_SYNTHETIC_LIVE runs=2 commands=%lu,%lu stalled=0x%08x image=%s\n",
           ran0, ran1, second, live);
    return 1;
}

static int fbd_write_synthetic(const char *path, const char *variant) {
    /* Synthetic placement at the start of the user partition; no game is involved. */
    const uint32_t list = 0x08800000u, verts = list + 0x10000u, init = list + 0x20000u;
    static const FbdSprite basic[6] = {
        { 0, 0, 480, 272, 0, 0xFF202020u },                 /* 0: clear colour and depth */
        { 40, 40, 200, 160, 30000, 0xFF0000E0u },           /* 1 */
        { 120, 100, 320, 220, 20000, 0xFF00E000u },         /* 2: partly behind 1 */
        { 250, 30, 440, 140, 40000, 0xFFE00000u },          /* 3: the mutants' draw */
        { 300, 120, 460, 250, 50000, 0x8000E0E0u },         /* 4: over part of 3 */
        { 10, 180, 110, 260, 10000, 0xFFE0E000u },          /* 5 */
    };
    static const FbdSprite overlap[3] = {
        { 0, 0, 480, 272, 0, 0xFF404040u },                 /* 0: clear */
        { 40, 40, 240, 200, 0, 0x800000FFu },               /* 1: red at alpha 0x80 ... */
        { 140, 100, 340, 240, 0, 0x8000FF00u },             /* ... and green over it, one PRIM */
    };
    static const FbdSprite wide[4] = {
        { 0, 0, 512, 272, 0, 0xFF202020u },                 /* 0: clear colour */
        { 40, 40, 200, 160, 0, 0xFF0000E0u },               /* 1 */
        { 120, 100, 320, 220, 0, 0xFF00E000u },             /* 2 */
        { 488, 40, 508, 200, 0, 0xFFE00000u },              /* 3: the mutants' draw */
    };
    static const FbdSprite one[1] = { { 0, 0, 16, 16, 0, 0xFF00E0E0u } };
    const uint32_t sprite = (0x04u << 24) | (6u << 16) | 2u;
    const uint32_t two_sprites = (0x04u << 24) | (6u << 16) | 4u;
    const uint32_t head[] = {
        0x9C000000u, 0x9D000000u | 512u,                        /* FBP 0x04000000, stride 512 */
        0x9E088000u, 0x9F000000u | 512u,                        /* ZBP 0x04088000, 512 */
        0xD4000000u, 0xD5000000u | 479u | (271u << 10),         /* scissor 480x272 */
        0x12000000u | (1u << 23) | (7u << 2) | (3u << 7),       /* through, 8888 colour, float xyz */
        0x10000000u | ((verts >> 24) << 16), 0x01000000u | (verts & 0xFFFFFFu),
    };
    const uint32_t basic_tail[] = {
        0xD2000003u,                                            /* 8888 */
        0xD3000701u, sprite, 0xD3000000u,                       /* 0: clear */
        0x23000001u, 0xDE000007u, 0xE7000000u,                  /* depth test GEQUAL, writes on */
        sprite, sprite, sprite, sprite, sprite,                 /* 1-5 */
        0x0F000000u, 0x0C000000u,
    };
    const uint32_t overlap_tail[] = {
        0xD2000000u,                                            /* 5650 */
        0xD3000701u, sprite, 0xD3000000u,                       /* 0: clear */
        0x21000001u, 0xDF000000u | 2u | (3u << 4),              /* blend SRC_ALPHA, 1-SRC_ALPHA, ADD */
        two_sprites,                                            /* 1 */
        0x0F000000u, 0x0C000000u,
    };
    const uint32_t wide_tail[] = {
        0xD2000003u,                                            /* 8888 */
        0xD5000000u | 511u | (271u << 10),                      /* scissor 512x272 */
        0xD3000301u, sprite, 0xD3000000u,                       /* 0: clear colour and stencil */
        sprite, sprite, sprite,                                 /* 1-3 */
        0x0F000000u, 0x0C000000u,
    };
    const uint32_t past_tail[] = {
        0xD2000003u,                                            /* 8888 */
        0xD5000000u | 600u | (271u << 10),                      /* scissor 601x272 */
        0xD3000301u, sprite, 0xD3000000u,                       /* 0: clear colour and stencil */
        sprite, sprite, sprite,                                 /* 1-3 */
        0x0F000000u, 0x0C000000u,
    };
    const uint32_t narrow_tail[] = {
        0xD2000003u, 0x9D000000u | 256u,                        /* 8888, stride 256 */
        0xD3000301u, sprite, 0xD3000000u,                       /* 0: clear colour and stencil */
        sprite, sprite, sprite,                                 /* 1-3 */
        0x0F000000u, 0x0C000000u,
    };
    const uint32_t stall_tail[FBD_STALL_SECOND] = {
        0xD2000003u,                                            /* 8888 */
        0xD3000701u, sprite, 0xD3000000u,                       /* 0: clear */
        sprite,                                                 /* 1, then the first stall address */
        sprite, sprite,                                         /* 2-3, then the second */
    };
    const uint32_t empty_tail[] = { 0xD2000003u, 0x0F000000u, 0x0C000000u };
    const uint32_t deep_tail[] = {
        0xD2000003u, 0x9D000000u | 1088u,                       /* stride 1088 */
        0xD5000000u | 15u | (15u << 10), sprite,
        0x0F000000u, 0x0C000000u,
    };
    /* "many": target i at VRAM offset i * 0x4000, stride 64, a 16x16 scissor, one sprite. */
    enum { FBD_MANY = FBD_MAX_REGIONS + 1 };
    static uint32_t many_tail[3 + FBD_MANY * 4 + 2];
    unsigned nmany = 0;
    many_tail[nmany++] = 0xD2000003u;
    many_tail[nmany++] = 0xD4000000u;
    many_tail[nmany++] = 0xD5000000u | 15u | (15u << 10);
    for (unsigned i = 0; i < FBD_MANY; i++) {
        many_tail[nmany++] = 0x9C000000u | ((i * 0x4000u) & 0xFFFFFFu);
        many_tail[nmany++] = 0x9D000000u | 64u;
        many_tail[nmany++] = 0x01000000u | (verts & 0xFFFFFFu);
        many_tail[nmany++] = sprite;
    }
    many_tail[nmany++] = 0x0F000000u;
    many_tail[nmany++] = 0x0C000000u;
    const FbdSprite *sprites;
    unsigned nsprites, ntail;
    const uint32_t *tail;
    if (strcmp(variant, "basic") == 0) {
        sprites = basic; nsprites = 6; tail = basic_tail;
        ntail = (unsigned)(sizeof basic_tail / sizeof basic_tail[0]);
    } else if (strcmp(variant, "overlap") == 0) {
        sprites = overlap; nsprites = 3; tail = overlap_tail;
        ntail = (unsigned)(sizeof overlap_tail / sizeof overlap_tail[0]);
    } else if (strcmp(variant, "wide") == 0) {
        sprites = wide; nsprites = 4; tail = wide_tail;
        ntail = (unsigned)(sizeof wide_tail / sizeof wide_tail[0]);
    } else if (strcmp(variant, "past") == 0) {
        sprites = wide; nsprites = 4; tail = past_tail;
        ntail = (unsigned)(sizeof past_tail / sizeof past_tail[0]);
    } else if (strcmp(variant, "narrow") == 0) {
        sprites = wide; nsprites = 4; tail = narrow_tail;
        ntail = (unsigned)(sizeof narrow_tail / sizeof narrow_tail[0]);
    } else if (strcmp(variant, "stall") == 0) {
        sprites = basic; nsprites = 4; tail = stall_tail; ntail = FBD_STALL_FIRST;
    } else if (strcmp(variant, "empty") == 0) {
        sprites = one; nsprites = 0; tail = empty_tail;
        ntail = (unsigned)(sizeof empty_tail / sizeof empty_tail[0]);
    } else if (strcmp(variant, "many") == 0) {
        sprites = one; nsprites = 1; tail = many_tail; ntail = nmany;
    } else if (strcmp(variant, "deep") == 0) {
        sprites = one; nsprites = 1; tail = deep_tail;
        ntail = (unsigned)(sizeof deep_tail / sizeof deep_tail[0]);
    } else {
        fprintf(stderr, "ge_replay: unknown synthetic capture %s\n", variant);
        return 0;
    }
    const int stall = strcmp(variant, "stall") == 0;
    /* The runtime's capture, armed for frame 1 before ge.c first reads its environment. */
    if (stall && (!replay_setenv("SR_GE_CAPTURE_FRAME", "1") ||
                  !replay_setenv("SR_GE_CAPTURE_PATH", path)))
        return 0;
    /* ge.c's own power-on state: run an empty list once. */
    fbd_put32(init, 0x0F000000u);
    fbd_put32(init + 4u, 0x0C000000u);
    if (ge_run_list(init, 0) != 0) return 0;
    GeState initial = *ge_state_ptr();
    for (unsigned i = 0; i < nsprites; i++) {
        uint32_t v = verts + i * 32u;
        fbd_put32(v, sprites[i].abgr);
        fbd_putf(v + 4u, sprites[i].x0);
        fbd_putf(v + 8u, sprites[i].y0);
        fbd_putf(v + 12u, sprites[i].z);
        fbd_put32(v + 16u, sprites[i].abgr);
        fbd_putf(v + 20u, sprites[i].x1);
        fbd_putf(v + 24u, sprites[i].y1);
        fbd_putf(v + 28u, sprites[i].z);
    }
    const unsigned nhead = (unsigned)(sizeof head / sizeof head[0]);
    for (unsigned i = 0; i < nhead; i++) fbd_put32(list + i * 4u, head[i]);
    for (unsigned i = 0; i < ntail; i++) fbd_put32(list + (nhead + i) * 4u, tail[i]);
    memset(SR_HOST_LINEAR(GE_CAPTURE_VRAM_BASE), 0, GE_CAPTURE_VRAM_SIZE);
    if (stall) return fbd_capture_stalled(path, list, nhead, stall_tail);
    static uint16_t zbuf[GE_CAPTURE_ZBUF_WORDS];
    if (!ge_capture_begin(path, 1, list, &initial, zbuf)) return 0;
    ge_capture_note_memory(list, (nhead + ntail) * 4u);
    if (nsprites) ge_capture_note_memory(verts, nsprites * 32u);
    return ge_capture_end(&initial);
}

typedef enum ReplayWallPhase {
    REPLAY_WALL_RESET = 0,
    REPLAY_WALL_FIXTURE_APPLY,
    REPLAY_WALL_GE_RESTORE,
    REPLAY_WALL_GE_LISTS,
    REPLAY_WALL_LOOP_OTHER,
    REPLAY_WALL_MATERIALIZE,
    REPLAY_WALL_PHASE_COUNT,
} ReplayWallPhase;

typedef struct ReplayWallPhaseStats {
    uint64_t calls;
    uint64_t ns;
} ReplayWallPhaseStats;

static int env_enabled(const char *name) {
    const char *value = getenv(name);
    return value && value[0] && strcmp(value, "0") != 0;
}

static uint64_t wall_phase_begin(int enabled) {
    return enabled ? SDL_GetTicksNS() : 0;
}

static void wall_phase_end(ReplayWallPhaseStats *phase, int enabled, uint64_t started) {
    if (!enabled) return;
    phase->calls++;
    phase->ns += SDL_GetTicksNS() - started;
}

static uint64_t primitive_profile_estimate_ns(uint64_t raw_ns, uint64_t samples,
                                              uint64_t eligible) {
    if (!raw_ns || !samples || !eligible) return 0;
    long double scaled = (long double)raw_ns * (long double)eligible / (long double)samples;
    if (scaled >= (long double)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)scaled;
}

/* The empty control is a separate interval, so subtracting it from a phase or
 * sampled-total interval would double-count work that is not inside that
 * interval.  Keep an explicit adjusted value for reports, equal to the raw
 * estimate until a future design puts the control machinery inside the timed
 * interval. */
static uint64_t primitive_profile_adjusted_estimate_ns(uint64_t raw_ns, uint64_t samples,
                                                       uint64_t eligible) {
    return primitive_profile_estimate_ns(raw_ns, samples, eligible);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 2; }
    if (strcmp(argv[1], "--fbd-self-check") == 0) return argc == 2 ? fbd_self_check() : 2;
    if (strcmp(argv[1], "--write-synthetic") == 0) {
        if (argc != 3 && argc != 4) { usage(argv[0]); return 2; }
        uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
        if (!arena) return 2;
        g_mem = arena + 0x08000000u;
        int ok = fbd_write_synthetic(argv[2], argc == 4 ? argv[3] : "basic");
        free(arena);
        if (!ok) { fprintf(stderr, "ge_replay: could not write %s\n", argv[2]); return 3; }
        printf("GE_REPLAY_SYNTHETIC path=%s\n", argv[2]);
        return 0;
    }
    const char *fixture_path = argv[1];
    const char *backend = "software";
    const char *output = "ge_replay.ppm";
    const char *fbd_mode = NULL;
    const char *fbd_report = NULL;
    const char *dst_read = NULL;
    unsigned long repeat = 1;
    const char *vram_output = NULL;
    int show_runs = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) backend = argv[++i];
        else if (strcmp(argv[i], "--repeat") == 0 && i + 1 < argc) {
            if (!replay_parse_count(argv[++i], &repeat)) { usage(argv[0]); return 2; }
        }
        else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) output = argv[++i];
        else if (strcmp(argv[i], "--runs") == 0) show_runs = 1;
        else if (strcmp(argv[i], "--vram") == 0 && i + 1 < argc) vram_output = argv[++i];
        else if (strcmp(argv[i], "--ge-thread") == 0) s_replay_on_thread = 1;
        else if (strcmp(argv[i], "--first-bad-draw") == 0) { if (!fbd_mode) fbd_mode = "auto"; }
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) fbd_mode = argv[++i];
        else if (strcmp(argv[i], "--report") == 0 && i + 1 < argc) fbd_report = argv[++i];
        else if (strcmp(argv[i], "--dst-read") == 0 && i + 1 < argc) dst_read = argv[++i];
        else { usage(argv[0]); return 2; }
    }
    /* The Vulkan backend's destination-read path (#2109, sdl3vk.h), which sdl3vk_init reads when
     * it makes the device: an argument, since cmd.exe takes no `VAR=value` prefix. */
    if (dst_read) {
        if (strcmp(dst_read, "snapshot") != 0 && strcmp(dst_read, "interlock") != 0) {
            usage(argv[0]); return 2;
        }
        if (!replay_setenv("SR_GPU_DST_READ", dst_read)) return 2;
    }
    if (fbd_mode) {
        /* A draw prefix stops through ge.c's draw observer, which keeps its lists on this thread. */
        if (s_replay_on_thread) { usage(argv[0]); return 2; }
        if (strcmp(fbd_mode, "auto") != 0 && strcmp(fbd_mode, "linear") != 0 &&
            strcmp(fbd_mode, "bisect") != 0) { usage(argv[0]); return 2; }
        backend = "vulkan";
    }
    int vulkan = strcmp(backend, "vulkan") == 0;
    if ((!vulkan && strcmp(backend, "software") != 0) || repeat == 0 || repeat > 1000000ul) {
        usage(argv[0]); return 2;
    }

    GeCaptureFixture fixture;
    if (!ge_capture_load(fixture_path, &fixture)) {
        fprintf(stderr, "ge_replay: invalid fixture %s\n", fixture_path);
        return 2;
    }
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) { ge_capture_free(&fixture); return 2; }
    g_mem = arena + 0x08000000u;
    sr_perf_init();

    if (vulkan) {
        if (!sdl3vk_init("Nakagawa GE replay") || !REPLAY_RENDERER(init)()) {
            fprintf(stderr, "ge_replay: Vulkan initialization failed\n");
            ge_capture_free(&fixture); free(arena);
            /* --first-bad-draw has nothing to compare without Vulkan: a skip, not a pass. */
            if (fbd_mode) { puts("GE_FIRST_BAD_DRAW result=SKIP reason=no-vulkan"); return 77; }
            return 2;
        }
        REPLAY_RENDERER(replay_stats_reset)();
    }
    if (fbd_mode) {
        char report[1024];
        if (fbd_report) snprintf(report, sizeof report, "%s", fbd_report);
        else snprintf(report, sizeof report, "%s.first-bad-draw", fixture_path);
        int rc = fbd_run(&fixture, fbd_mode, report);
        REPLAY_RENDERER(shutdown)(); sdl3vk_shutdown();
        ge_capture_free(&fixture);
        free(arena);
        return rc;
    }
    ge_cpu_profile_reset();
    if (s_replay_on_thread && !ge_thread_start()) return 2;

    int wall_profile = env_enabled("SR_GE_REPLAY_WALL_PROFILE") ||
                       env_enabled("SR_GPU_CPU_PROFILE");
    ReplayWallPhaseStats wall_stats[REPLAY_WALL_PHASE_COUNT] = {{0}};
    uint64_t prior_assigned_ns = 0;
    uint64_t started = SDL_GetTicksNS();
    for (unsigned long i = 0; i < repeat; i++) {
        uint64_t frame_started = wall_phase_begin(wall_profile);
        uint64_t phase_started = wall_phase_begin(wall_profile);
        if (vulkan && !REPLAY_RENDERER(replay_reset)()) return 3;
        wall_phase_end(&wall_stats[REPLAY_WALL_RESET], wall_profile, phase_started);
        phase_started = wall_phase_begin(wall_profile);
        if (!ge_capture_apply(&fixture, ge_state_ptr(), replay_apply_zbuf())) return 3;
        wall_phase_end(&wall_stats[REPLAY_WALL_FIXTURE_APPLY], wall_profile, phase_started);
        phase_started = wall_phase_begin(wall_profile);
        ge_replay_restore(&fixture.initial_state, fixture.initial_zbuf);
        wall_phase_end(&wall_stats[REPLAY_WALL_GE_RESTORE], wall_profile, phase_started);
        phase_started = wall_phase_begin(wall_profile);
        for (uint32_t list = 0; list < fixture.list_count; list++) {
            uint32_t next = replay_run(&fixture, list);
            if (show_runs && i == 0)
                printf("GE_REPLAY_RUN list=%u addr=0x%08x resume=%u stall=0x%08x end=0x%08x "
                       "commands=%u\n", list, fixture.list_addrs[list],
                       fixture.runs[list].flags & GE_CAPTURE_RUN_RESUME,
                       fixture.runs[list].stall_addr, next, replay_run_commands());
            if (!replay_run_matches(&fixture, list, next)) {
                fprintf(stderr, "ge_replay: the replay left the capture at iteration %lu\n", i);
                return 3;
            }
        }
        wall_phase_end(&wall_stats[REPLAY_WALL_GE_LISTS], wall_profile, phase_started);
        if (wall_profile) {
            uint64_t frame_ns = SDL_GetTicksNS() - frame_started;
            uint64_t assigned_ns = 0;
            for (unsigned phase = REPLAY_WALL_RESET; phase <= REPLAY_WALL_GE_LISTS; phase++)
                assigned_ns += wall_stats[phase].ns;
            uint64_t frame_assigned_ns = assigned_ns - prior_assigned_ns;
            prior_assigned_ns = assigned_ns;
            wall_stats[REPLAY_WALL_LOOP_OTHER].calls++;
            wall_stats[REPLAY_WALL_LOOP_OTHER].ns +=
                frame_ns > frame_assigned_ns ? frame_ns - frame_assigned_ns : 0;
        }
    }
    uint64_t materialize_started = wall_phase_begin(wall_profile);
    if (vulkan && !REPLAY_RENDERER(capture_materialize)()) return 3;
    wall_phase_end(&wall_stats[REPLAY_WALL_MATERIALIZE], wall_profile, materialize_started);
    uint64_t elapsed = SDL_GetTicksNS() - started;
    if (!write_ppm(output, ge_state_ptr())) {
        fprintf(stderr, "ge_replay: could not write %s\n", output);
        return 3;
    }
    if (vram_output && !write_vram(vram_output)) {
        fprintf(stderr, "ge_replay: could not write %s\n", vram_output);
        return 3;
    }
    GeGpuReplayStats stats;
    memset(&stats, 0, sizeof(stats));
    if (vulkan) REPLAY_RENDERER(replay_stats_get)(&stats);
    GeGpuCpuProfileStats cpu_stats;
    memset(&cpu_stats, 0, sizeof(cpu_stats));
    if (vulkan) REPLAY_RENDERER(cpu_profile_stats_get)(&cpu_stats);
    GeCpuProfileStats ge_cpu_stats;
    memset(&ge_cpu_stats, 0, sizeof(ge_cpu_stats));
    ge_cpu_profile_get(&ge_cpu_stats);
    /* An enabled GE CPU profile is checked against the relations its producers establish.
     * A violation is printed with the numbers and fails the run (exit 4), and
     * tools/ge_replay_metrics.py refuses to parse a profile reported as FAIL. */
    int ge_cpu_validated = ge_cpu_stats.enabled || ge_cpu_stats.primitive_profile_enabled;
    char ge_cpu_detail[256] = "";
    uint32_t ge_cpu_failed = ge_cpu_validated
        ? ge_cpu_profile_validate(&ge_cpu_stats, ge_cpu_detail, sizeof ge_cpu_detail) : 0u;
    static const char *boundary_names[GEGPU_BOUNDARY_COUNT] = {
        "render_snapshot", "texture_upload", "target_upload", "depth_upload",
        "readback", "present", "lifetime", "other",
    };
    printf("GE_REPLAY backend=%s repeats=%lu wall_ms=%.3f ms_per_frame=%.6f frame=%u lists=%u pages=%u "
           "fbp=0x%08x fbw=%u fbfmt=%u "
           "queue_submits=%llu render_submits=%llu render_waits=%llu render_wait_ms=%.3f "
           "snapshot_requests=%llu snapshot_copies=%llu snapshot_submits=%llu "
           "snapshot_waits=%llu snapshot_wait_ms=%.3f mixed_submits=%llu mixed_waits=%llu mixed_wait_ms=%.3f "
           "batches=%llu draws=%llu upload_ring_reservations=%llu upload_ring_bytes=%llu "
           "upload_ring_wraps=%llu upload_ring_fallbacks=%llu upload_ring_high_water=%llu output=%s\n",
           backend, repeat, (double)elapsed / 1000000.0,
           (double)elapsed / 1000000.0 / (double)repeat,
           fixture.frame, fixture.list_count, fixture.page_count,
           ge_state_ptr()->fbp, ge_state_ptr()->fbw, ge_state_ptr()->fbfmt,
           stats.queue_submits, stats.render_submits, stats.render_waits,
           (double)stats.render_wait_ns / 1000000.0,
           stats.snapshot_requests, stats.snapshot_copies, stats.snapshot_submits,
           stats.snapshot_waits, (double)stats.snapshot_wait_ns / 1000000.0,
           stats.mixed_submits,
           stats.mixed_waits, (double)stats.mixed_wait_ns / 1000000.0,
           stats.batches, stats.draws,
           stats.upload_ring_reservations, stats.upload_ring_bytes,
           stats.upload_ring_wraps, stats.upload_ring_fallbacks,
           stats.upload_ring_high_water, output);
    replay_report_stopped(&fixture);
    fflush(stdout);
    if (vulkan) {
        for (unsigned i = 0; i < GEGPU_BOUNDARY_COUNT; i++) {
            const GeGpuReplayBoundaryStats *b = &stats.boundary[i];
            printf("GE_REPLAY_BOUNDARY reason=%s submits=%llu submit_ms=%.3f waits=%llu wait_ms=%.3f total_ms=%.3f\n",
                   boundary_names[i], b->submits, (double)b->submit_ns / 1000000.0,
                   b->waits, (double)b->wait_ns / 1000000.0,
                   (double)(b->submit_ns + b->wait_ns) / 1000000.0);
        }
        fflush(stdout);
    }
    if (vulkan && cpu_stats.enabled) {
        static const char *phase_names[GEGPU_CPU_PHASE_COUNT] = {
            "state_prep", "state_key", "pipeline_lookup", "pipeline_create",
            "descriptor_alloc", "descriptor_update", "bind_record", "object_lookup",
            "texture_decode", "texture_shadow", "vertex_prep", "snapshot_target", "snapshot_decision",
            "snapshot_region", "snapshot_metadata", "command_record", "memcpy",
            "heap",
        };
        for (unsigned i = 0; i < GEGPU_CPU_PHASE_COUNT; i++) {
            const GeGpuCpuPhaseStats *p = &cpu_stats.phase[i];
            printf("GE_REPLAY_CPU phase=%s calls=%llu ns=%llu ms=%.6f\n",
                   phase_names[i], p->calls, p->ns, (double)p->ns / 1000000.0);
        }
        printf("GE_REPLAY_CPU_COUNTS state_key_builds=%llu state_cache_hits=%llu state_cache_misses=%llu "
               "pipeline_hits=%llu pipeline_misses=%llu pipeline_creations=%llu "
               "descriptor_allocations=%llu descriptor_updates=%llu pipeline_binds=%llu "
               "pipeline_bind_redundant=%llu descriptor_binds=%llu descriptor_bind_redundant=%llu "
               "texture_hits=%llu texture_misses=%llu texture_shadow_checks=%llu "
               "texture_shadow_hits=%llu texture_shadow_bytes=%llu "
               "snapshot_requests=%llu snapshot_copies=%llu "
               "vertex_bytes=%llu memcpy_bytes=%llu "
               "target_calls=%llu target_fast_hits=%llu target_acquires=%llu "
               "ensure_room_calls=%llu ensure_room_flushes=%llu "
               "append_calls=%llu append_compare_calls=%llu append_merges=%llu\n",
               cpu_stats.state_key_builds, cpu_stats.state_cache_hits, cpu_stats.state_cache_misses,
               cpu_stats.pipeline_hits, cpu_stats.pipeline_misses, cpu_stats.pipeline_creations,
               cpu_stats.descriptor_allocations, cpu_stats.descriptor_updates,
               cpu_stats.pipeline_binds, cpu_stats.pipeline_bind_redundant,
               cpu_stats.descriptor_binds, cpu_stats.descriptor_bind_redundant,
               cpu_stats.texture_hits, cpu_stats.texture_misses,
               cpu_stats.texture_shadow_checks, cpu_stats.texture_shadow_hits,
               cpu_stats.texture_shadow_bytes,
               cpu_stats.snapshot_requests, cpu_stats.snapshot_copies,
               cpu_stats.vertex_bytes, cpu_stats.memcpy_bytes,
               cpu_stats.target_calls, cpu_stats.target_fast_hits, cpu_stats.target_acquires,
               cpu_stats.ensure_room_calls, cpu_stats.ensure_room_flushes,
               cpu_stats.append_calls, cpu_stats.append_compare_calls,
               cpu_stats.append_merges);
        for (unsigned i = 0; i < GEGPU_CPU_PHASE_COUNT; i++) {
            const GeGpuCpuPhaseStats *p = &cpu_stats.hook_phase[i];
            printf("GE_REPLAY_HOOK_CPU phase=%s calls=%llu ns=%llu ms=%.6f\n",
                   phase_names[i], p->calls, p->ns, (double)p->ns / 1000000.0);
        }
        printf("GE_REPLAY_HOOK_COUNTS calls=%llu submit_ns=%llu wait_ns=%llu\n",
               cpu_stats.hook_calls, cpu_stats.hook_submit_ns, cpu_stats.hook_wait_ns);
        fflush(stdout);
    }
    if (ge_cpu_validated) {
        printf("GE_REPLAY_GE_CPU_VALIDATION status=%s failed=", ge_cpu_failed ? "FAIL" : "PASS");
        if (!ge_cpu_failed) fputs("none", stdout);
        for (unsigned i = 0, n = 0; i < GE_PROFILE_CHECK_COUNT; i++)
            if (ge_cpu_failed & GE_PROFILE_CHECK_MASK(i))
                printf("%s%s", n++ ? "," : "", ge_profile_check_name((GeProfileCheck)i));
        putchar('\n');
        fflush(stdout);
        if (ge_cpu_failed)
            fprintf(stderr, "ge_replay: GE CPU profile failed validation: %s\n", ge_cpu_detail);
    }
    if (ge_cpu_stats.enabled) {
        static const char *phase_names[GE_CPU_PHASE_COUNT] = {
            "list_total", "command_dispatch", "primitive", "gpu_hook", "block_transfer", "clut_load", "flush",
        };
        for (unsigned i = 0; i < GE_CPU_PHASE_COUNT; i++) {
            const GeCpuPhaseStats *p = &ge_cpu_stats.phase[i];
            printf("GE_REPLAY_GE_CPU phase=%s calls=%llu ns=%llu ms=%.6f\n",
                   phase_names[i], (unsigned long long)p->calls,
                   (unsigned long long)p->ns, (double)p->ns / 1000000.0);
        }
        printf("GE_REPLAY_GE_CPU_COUNTS commands=%llu primitive_commands=%llu primitive_vertices=%llu "
               "vertex_decode_uses=%llu strip_vertices_reused=%llu "
               "prim_type0=%llu prim_type1=%llu prim_type2=%llu "
               "prim_type3=%llu prim_type4=%llu prim_type5=%llu prim_type6=%llu prim_type7=%llu "
               "block_transfers=%llu clut_loads=%llu flushes=%llu\n",
               (unsigned long long)ge_cpu_stats.commands,
               (unsigned long long)ge_cpu_stats.primitive_commands,
               (unsigned long long)ge_cpu_stats.primitive_vertices,
               (unsigned long long)ge_cpu_stats.vertex_decode_uses,
               (unsigned long long)ge_cpu_stats.strip_vertices_reused,
               (unsigned long long)ge_cpu_stats.primitive_type[0],
               (unsigned long long)ge_cpu_stats.primitive_type[1],
               (unsigned long long)ge_cpu_stats.primitive_type[2],
               (unsigned long long)ge_cpu_stats.primitive_type[3],
               (unsigned long long)ge_cpu_stats.primitive_type[4],
               (unsigned long long)ge_cpu_stats.primitive_type[5],
               (unsigned long long)ge_cpu_stats.primitive_type[6],
               (unsigned long long)ge_cpu_stats.primitive_type[7],
               (unsigned long long)ge_cpu_stats.block_transfers,
               (unsigned long long)ge_cpu_stats.clut_loads,
               (unsigned long long)ge_cpu_stats.flushes);
        fflush(stdout);
    }
    if (ge_cpu_stats.primitive_profile_enabled) {
        static const char *phase_names[GE_PRIM_PROFILE_PHASE_COUNT] = {
            "vertex_fetch_decode", "transform", "lighting",
            "clipping_acceptance", "primitive_assembly",
        };
        printf("GE_REPLAY_GE_PRIM_PROFILE_CONFIG stride=%u timer_pair_ns=%llu\n",
               ge_cpu_stats.primitive_profile_stride,
               (unsigned long long)ge_cpu_stats.primitive_profile_timer_pair_ns);
        for (unsigned i = 0; i < GE_PRIM_PROFILE_PHASE_COUNT; i++) {
            const GeCpuPhaseStats *p = &ge_cpu_stats.primitive_profile_phase[i];
            uint64_t eligible = ge_cpu_stats.primitive_profile_eligible[i];
            uint64_t estimate = primitive_profile_estimate_ns(p->ns, p->calls, eligible);
            printf("GE_REPLAY_GE_PRIM_PROFILE phase=%s calls=%llu ns=%llu ms=%.6f "
                   "eligible=%llu estimated_ns=%llu estimated_ms=%.6f\n",
                   phase_names[i], (unsigned long long)p->calls,
                   (unsigned long long)p->ns, (double)p->ns / 1000000.0,
                   (unsigned long long)eligible, (unsigned long long)estimate,
                   (double)estimate / 1000000.0);
        }
        if (ge_cpu_stats.primitive_profile_calibration_enabled) {
            const GeCpuPhaseStats *control = &ge_cpu_stats.primitive_profile_empty_control;
            const GeCpuPhaseStats *total = &ge_cpu_stats.primitive_profile_sampled_total;
            uint64_t total_eligible = ge_cpu_stats.primitive_profile_triangle_candidates;
            uint64_t total_estimate = primitive_profile_estimate_ns(total->ns, total->calls,
                                                                    total_eligible);
            uint64_t total_adjusted = primitive_profile_adjusted_estimate_ns(
                total->ns, total->calls, total_eligible);
            printf("GE_REPLAY_GE_PRIM_PROFILE_CALIBRATION enabled=1 adjustment=none\n");
            printf("GE_REPLAY_GE_PRIM_PROFILE_CONTROL calls=%llu ns=%llu ms=%.6f per_call_ns=%llu\n",
                   (unsigned long long)control->calls, (unsigned long long)control->ns,
                   (double)control->ns / 1000000.0,
                   (unsigned long long)(control->calls ? control->ns / control->calls : 0));
            printf("GE_REPLAY_GE_PRIM_PROFILE_TOTAL calls=%llu ns=%llu ms=%.6f "
                   "eligible=%llu estimated_ns=%llu estimated_ms=%.6f\n",
                   (unsigned long long)total->calls, (unsigned long long)total->ns,
                   (double)total->ns / 1000000.0, (unsigned long long)total_eligible,
                   (unsigned long long)total_estimate, (double)total_estimate / 1000000.0);
            printf("GE_REPLAY_GE_PRIM_PROFILE_TOTAL_ADJUSTED estimated_ns=%llu estimated_ms=%.6f\n",
                   (unsigned long long)total_adjusted, (double)total_adjusted / 1000000.0);
            for (unsigned i = 0; i < GE_PRIM_PROFILE_PHASE_COUNT; i++) {
                const GeCpuPhaseStats *p = &ge_cpu_stats.primitive_profile_phase[i];
                uint64_t eligible = ge_cpu_stats.primitive_profile_eligible[i];
                uint64_t adjusted = primitive_profile_adjusted_estimate_ns(
                    p->ns, p->calls, eligible);
                printf("GE_REPLAY_GE_PRIM_PROFILE_ADJUSTED phase=%s estimated_ns=%llu estimated_ms=%.6f\n",
                       phase_names[i], (unsigned long long)adjusted,
                       (double)adjusted / 1000000.0);
            }
        }
        printf("GE_REPLAY_GE_PRIM_PROFILE_COUNTS vertices=%llu transform_vertices=%llu "
               "triangle_candidates=%llu\n",
               (unsigned long long)ge_cpu_stats.primitive_profile_vertices,
               (unsigned long long)ge_cpu_stats.primitive_profile_transform_vertices,
               (unsigned long long)ge_cpu_stats.primitive_profile_triangle_candidates);
        uint64_t primitive_commands = 0, submitted_primitives = 0;
        for (unsigned i = 0; i < 8; i++) {
            primitive_commands += ge_cpu_stats.primitive_profile_commands[i];
            submitted_primitives += ge_cpu_stats.primitive_profile_submitted[i];
        }
        printf("GE_REPLAY_GE_PRIM_PROFILE_POPULATION commands=%llu submitted=%llu "
               "vertex_references=%llu triangle_vertex_references=%llu "
               "non_triangle_vertex_references=%llu vertex_uses=%llu "
               "triangle_vertex_uses=%llu non_triangle_vertex_uses=%llu "
               "through_vertex_uses=%llu transform_vertex_uses=%llu "
               "actual_decoded_vertices=%llu actual_transformed_vertices=%llu "
               "actual_through_vertices=%llu strip_cache_commands=%llu strip_cache_hits=%llu "
               "vertex_cache_hits=%llu "
               "through_triangle_candidates=%llu transform_triangle_candidates=%llu "
               "transform_triangles_drawn=%llu transform_triangles_clipped=%llu "
               "transform_triangles_rejected=%llu non_triangle_primitives=%llu "
               "vertex_rejects=%llu patch_commands=%llu patch_control_vertices=%llu\n",
               (unsigned long long)primitive_commands,
               (unsigned long long)submitted_primitives,
               (unsigned long long)ge_cpu_stats.primitive_profile_vertex_references,
               (unsigned long long)ge_cpu_stats.primitive_profile_triangle_vertex_references,
               (unsigned long long)ge_cpu_stats.primitive_profile_non_triangle_vertex_references,
               (unsigned long long)ge_cpu_stats.primitive_profile_vertices,
               (unsigned long long)ge_cpu_stats.primitive_profile_triangle_vertex_uses,
               (unsigned long long)ge_cpu_stats.primitive_profile_non_triangle_vertex_uses,
               (unsigned long long)ge_cpu_stats.primitive_profile_through_vertex_uses,
               (unsigned long long)ge_cpu_stats.primitive_profile_transform_vertex_uses,
               (unsigned long long)ge_cpu_stats.primitive_profile_actual_decoded_vertices,
               (unsigned long long)ge_cpu_stats.primitive_profile_actual_transformed_vertices,
               (unsigned long long)ge_cpu_stats.primitive_profile_actual_through_vertices,
               (unsigned long long)ge_cpu_stats.primitive_profile_strip_cache_commands,
               (unsigned long long)ge_cpu_stats.primitive_profile_strip_cache_hits,
               (unsigned long long)ge_cpu_stats.primitive_profile_vertex_cache_hits,
               (unsigned long long)ge_cpu_stats.primitive_profile_through_triangle_candidates,
               (unsigned long long)ge_cpu_stats.primitive_profile_transform_triangle_candidates,
               (unsigned long long)ge_cpu_stats.primitive_profile_transform_triangles_drawn,
               (unsigned long long)ge_cpu_stats.primitive_profile_transform_triangles_clipped,
               (unsigned long long)ge_cpu_stats.primitive_profile_transform_triangles_rejected,
               (unsigned long long)ge_cpu_stats.primitive_profile_non_triangle_primitives,
               (unsigned long long)ge_cpu_stats.primitive_profile_vertex_rejects,
               (unsigned long long)ge_cpu_stats.primitive_profile_patch_commands,
               (unsigned long long)ge_cpu_stats.primitive_profile_patch_control_vertices);
        printf("GE_REPLAY_GE_PRIM_PROFILE_TYPES commands_type0=%llu commands_type1=%llu "
               "commands_type2=%llu commands_type3=%llu commands_type4=%llu "
               "commands_type5=%llu commands_type6=%llu commands_type7=%llu "
               "submitted_type0=%llu submitted_type1=%llu submitted_type2=%llu "
               "submitted_type3=%llu submitted_type4=%llu submitted_type5=%llu "
               "submitted_type6=%llu submitted_type7=%llu\n",
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[0],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[1],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[2],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[3],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[4],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[5],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[6],
               (unsigned long long)ge_cpu_stats.primitive_profile_commands[7],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[0],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[1],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[2],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[3],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[4],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[5],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[6],
               (unsigned long long)ge_cpu_stats.primitive_profile_submitted[7]);
        fflush(stdout);
    }
    if (vulkan && cpu_stats.enabled && ge_cpu_stats.enabled) {
        uint64_t renderer_ns = 0;
        for (unsigned i = 0; i < GEGPU_CPU_PHASE_COUNT; i++)
            renderer_ns += cpu_stats.hook_phase[i].ns;
        uint64_t list_ns = ge_cpu_stats.phase[GE_CPU_LIST_TOTAL].ns;
        uint64_t command_ns = ge_cpu_stats.phase[GE_CPU_COMMAND_DISPATCH].ns;
        uint64_t primitive_ns = ge_cpu_stats.phase[GE_CPU_PRIMITIVE].ns;
        uint64_t gpu_hook_ns = ge_cpu_stats.phase[GE_CPU_GPU_HOOK].ns;
        uint64_t block_ns = ge_cpu_stats.phase[GE_CPU_BLOCK_TRANSFER].ns;
        uint64_t clut_ns = ge_cpu_stats.phase[GE_CPU_CLUT_LOAD].ns;
        uint64_t flush_ns = ge_cpu_stats.phase[GE_CPU_FLUSH].ns;
        uint64_t top_assigned = command_ns + primitive_ns + block_ns + clut_ns + flush_ns;
        uint64_t hook_assigned = renderer_ns + cpu_stats.hook_submit_ns + cpu_stats.hook_wait_ns;
        printf("GE_REPLAY_HIERARCHY list_ns=%llu command_ns=%llu primitive_ns=%llu "
               "primitive_frontend_ns=%llu gpu_hook_ns=%llu block_ns=%llu clut_ns=%llu "
               "flush_ns=%llu list_residual_ns=%llu hook_renderer_ns=%llu hook_submit_ns=%llu "
               "hook_wait_ns=%llu hook_residual_ns=%llu\n",
               (unsigned long long)list_ns, (unsigned long long)command_ns,
               (unsigned long long)primitive_ns,
               (unsigned long long)(primitive_ns > gpu_hook_ns ? primitive_ns - gpu_hook_ns : 0),
               (unsigned long long)gpu_hook_ns, (unsigned long long)block_ns,
               (unsigned long long)clut_ns, (unsigned long long)flush_ns,
               (unsigned long long)(list_ns > top_assigned ? list_ns - top_assigned : 0),
               (unsigned long long)renderer_ns,
               (unsigned long long)cpu_stats.hook_submit_ns,
               (unsigned long long)cpu_stats.hook_wait_ns,
               (unsigned long long)(gpu_hook_ns > hook_assigned ? gpu_hook_ns - hook_assigned : 0));
        fflush(stdout);
    }
    if (wall_profile) {
        static const char *phase_names[REPLAY_WALL_PHASE_COUNT] = {
            "replay_reset", "fixture_apply", "ge_restore", "ge_lists", "loop_other", "materialize",
        };
        static const char *class_names[REPLAY_WALL_PHASE_COUNT] = {
            "HARNESS-ONLY", "HARNESS-ONLY", "HARNESS-ONLY", "PRODUCTION-RELEVANT",
            "HARNESS-ONLY", "PRODUCTION-RELEVANT",
        };
        for (unsigned i = 0; i < REPLAY_WALL_PHASE_COUNT; i++) {
            const ReplayWallPhaseStats *p = &wall_stats[i];
            printf("GE_REPLAY_WALL_PHASE phase=%s classification=%s calls=%llu ns=%llu ms=%.6f\n",
                   phase_names[i], class_names[i], (unsigned long long)p->calls,
                   (unsigned long long)p->ns, (double)p->ns / 1000000.0);
        }
        fflush(stdout);
    }

    if (vulkan) { REPLAY_RENDERER(shutdown)(); sdl3vk_shutdown(); }
    ge_capture_free(&fixture);
    free(arena);
    return ge_cpu_failed ? 4 : 0;
}
