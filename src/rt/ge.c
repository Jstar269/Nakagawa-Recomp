// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
//
/*
 * Walks a PSP GE command list and maintains the rendering state, then rasterises PRIM commands
 * into the framebuffer in guest VRAM.
 *
 * Through-mode (2D, screen-space UI/HUD) and transform-mode (3D, full T&L pipeline) are both
 * handled. Transform-mode does: world*view*proj matrix multiply, perspective divide, viewport
 * transform, per-vertex lighting (ambient/diffuse/specular, directional+point lights), fog,
 * depth test, perspective-correct UV interpolation with TEXSCALE/TEXOFFSET, and flat/gouraud
 * shading. Points, lines, triangles (list/strip/fan) and sprites are rasterised.
 *
 * Per-fragment: texturing (5650/5551/4444/8888/CLUT4/8/16/32/DXT1/3/5, swizzled or linear,
 * bilinear; DXT is inherently block-tiled and never swizzled; mip levels 0-7 chosen by the
 * TEXLEVEL automatic, constant or slope level of detail, nearest or blended, in
 * tex_detail16),
 * programmable alpha test, colour test, alpha blending (full factor/equation set), stencil
 * test/ops (PSP stencil lives in destination alpha), logic ops, 4x4 ordered dithering,
 * colour/alpha write masks, scissor, and a software 16-bit depth buffer.
 *
 * Geometry: multi-weight vertex skinning (up to 8 bone matrices, decode_model_vtx) and
 * morph blending (up to 8 targets, read_pos/read_tc/read_nrm/read_color), plus Bezier and
 * B-spline patch primitives tessellated by the active PATCHDIVISION factors (draw_patch).
 *
 * Conditional rendering: BOUNDINGBOX records whether its box can be visible and BJUMP skips
 * the object when it cannot (ge_bounding_box_visible): an empty box, or one wholly beyond one
 * scissor edge or past the near or far plane, as public PSP recordings have it.
 *
 * Per-level CLUTs: TEXMODE bit 8 moves level L of a CLUT4 or CLUT8 texture L x 16 or
 * L x 256 entries further into CLUT RAM, as PSP-GE-MIP-002 measured (clut_index). The
 * Vulkan backend decodes every level through the same lookup. The TEXLEVEL slope mode
 * is emulated (tex_detail16).
 */

/*
 * Each GE command word is (cmd<<24)|data24. Command numbers follow PPSSPP GECommands.h.
 */

#define _CRT_SECURE_NO_WARNINGS
/* Only the standalone VRAM decoder build (nk_cli compiles it with -std=c99) needs the
 * POSIX declarations; defining the macro in the runtime build would also remove the
 * glibc default feature set that build gets from an unset macro. */
#if defined(SR_GE_VRAM_DECODER_CLI) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "recomp.h"
#include "ge_shared.h"
#include "ge_scene.h"
#include "ge_capture.h"
#include "flight_recorder.h"
#include "strbuf.h"
#include "state_direct.h"   /* direct save states: the software GE (#2146) */
#include "ace.h"            /* the host twin's switch (#2050): Ace Mode and its launch line */

#include <stdint.h>
#include <float.h>
#include <inttypes.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern uint64_t SR_HOST_CLOCK(void);

/* The GE's own 32-bit load. sr_r32 answers a CPU load of the word at 0x04084000 with the GE
 * status value (recomp.h sr_r32_slow), a CPU-side shim; the GE reads the VRAM bytes there (a
 * texel, a CLUT word, a framebuffer pixel), so that word is read as two halfwords, which
 * sr_r16 serves from VRAM with the same read preparation. */
static uint32_t ge_r32(uint32_t addr) {
    if ((addr & 0xFFFFFFFCu) == 0x04084000u)
        return (uint32_t)sr_r16(addr) | ((uint32_t)sr_r16(addr + 2u) << 16);
    return sr_r32(addr);
}

/* The GE's reads of main RAM a backend's colour target may cover (#3286, ge_shared.h). */
uint32_t g_ge_ram_lo, g_ge_ram_hi;
int g_ge_whole_depth;
static void ge_ram_target_failure(void);

static inline int ge_ram_target_overlaps(uint32_t addr, uint32_t bytes) {
    const uint32_t phys = addr & 0x0FFFFFFFu;
    return __builtin_expect(g_ge_ram_hi != 0u, 0) && phys < g_ge_ram_hi && (uint64_t)phys + bytes > g_ge_ram_lo;
}

static __attribute__((noinline)) void ge_ram_target_prepare(uint32_t addr, uint32_t bytes);

static inline void ge_ram_read_prepare(uint32_t addr, uint32_t bytes) {
    if (ge_ram_target_overlaps(addr, bytes)) ge_ram_target_prepare(addr, bytes);
}

/* Keep fixture tracking local to the GE implementation: generated guest code and unrelated
 * HLE memory accesses retain their normal zero-overhead accessors. */
static uint8_t ge_capture_r8(uint32_t addr) { ge_capture_note_memory(addr, 1); return sr_r8(addr); }
static uint16_t ge_capture_r16(uint32_t addr) { ge_capture_note_memory(addr, 2); return sr_r16(addr); }
static uint32_t ge_capture_r32(uint32_t addr) { ge_capture_note_memory(addr, 4); return ge_r32(addr); }
/* Set around the GE's own guest stores, so sr_ge_vram_write_commit tells a CPU store to VRAM
 * (which the capture's begin-time VRAM copy lacks) from one the replay makes itself. */
static int s_ge_capture_own_store;
static void ge_capture_w16(uint32_t addr, uint16_t value) {
    const uint8_t bytes[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
    ge_capture_note_write(addr, bytes, 2);
    s_ge_capture_own_store = 1;
    sr_w16(addr, value);
    s_ge_capture_own_store = 0;
}
static void ge_capture_w32(uint32_t addr, uint32_t value) {
    const uint8_t bytes[4] = { (uint8_t)value, (uint8_t)(value >> 8),
                               (uint8_t)(value >> 16), (uint8_t)(value >> 24) };
    ge_capture_note_write(addr, bytes, 4);
    s_ge_capture_own_store = 1;
    sr_w32(addr, value);
    s_ge_capture_own_store = 0;
}

#undef MEM_R8
#undef MEM_R16
#undef MEM_R32
#undef MEM_W16
#undef MEM_W32
#ifdef SR_GE_VRAM_DECODER_CLI
int ge_vram_cli_bad_read;   /* set by a read outside the image; ge_vram_cli.c reads it */
static uint8_t ge_vram_cli_read8(uint32_t addr) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys < GE_CAPTURE_VRAM_BASE || phys >= GE_CAPTURE_VRAM_BASE + GE_CAPTURE_VRAM_SIZE) {
        ge_vram_cli_bad_read = 1;
        return 0;
    }
    return *(const uint8_t *)SR_HOST(phys);
}
static uint16_t ge_vram_cli_read16(uint32_t addr) {
    return (uint16_t)ge_vram_cli_read8(addr) |
           (uint16_t)((uint16_t)ge_vram_cli_read8(addr + 1u) << 8);
}
static uint32_t ge_vram_cli_read32(uint32_t addr) {
    return (uint32_t)ge_vram_cli_read8(addr) |
           ((uint32_t)ge_vram_cli_read8(addr + 1u) << 8) |
           ((uint32_t)ge_vram_cli_read8(addr + 2u) << 16) |
           ((uint32_t)ge_vram_cli_read8(addr + 3u) << 24);
}
#define MEM_R8(a) ge_vram_cli_read8((a))
#define MEM_R16(a) ge_vram_cli_read16((a))
#define MEM_R32(a) ge_vram_cli_read32((a))
#define MEM_W16(a, v) ((void)(a), (void)(v))
#define MEM_W32(a, v) ((void)(a), (void)(v))
#else
#define MEM_R8(a) (ge_ram_read_prepare((a), 1u), g_ge_capture_active ? ge_capture_r8((a)) : sr_r8((a)))
#define MEM_R16(a) (ge_ram_read_prepare((a), 2u), g_ge_capture_active ? ge_capture_r16((a)) : sr_r16((a)))
#define MEM_R32(a) (ge_ram_read_prepare((a), 4u), g_ge_capture_active ? ge_capture_r32((a)) : ge_r32((a)))
#define MEM_W16(a, v) (g_ge_capture_active ? ge_capture_w16((a), (uint16_t)(v)) : sr_w16((a), (uint16_t)(v)))
#define MEM_W32(a, v) (g_ge_capture_active ? ge_capture_w32((a), (uint32_t)(v)) : sr_w32((a), (uint32_t)(v)))
#endif

/* Wall-clock ms for GESTAT, from the host's monotonic clock. clock() is wall time only on MinGW;
 * on glibc it is the process's CPU time over all threads, so a Linux run reported worker time
 * and missed sleeps. */
static unsigned long wall_ms(void) { return (unsigned long)(SR_HOST_CLOCK() / 1000000u); }

/* ---- command numbers (subset) ---- */
enum {
    GE_NOP = 0x00, GE_VADDR = 0x01, GE_IADDR = 0x02, GE_PRIM = 0x04,
    GE_BEZIER = 0x05, GE_SPLINE = 0x06, GE_BOUNDINGBOX = 0x07,
    GE_JUMP = 0x08, GE_BJUMP = 0x09, GE_CALL = 0x0A, GE_RET = 0x0B,
    GE_END = 0x0C, GE_FINISH = 0x0F, GE_SIGNAL = 0x0E,
    GE_VERTEXTYPE = 0x12,
    GE_BASE = 0x10, GE_OFFSETADDR = 0x13, GE_ORIGIN = 0x14,
    GE_REGION1 = 0x15, GE_REGION2 = 0x16,
    GE_LIGHTINGENABLE = 0x17, GE_LIGHTENABLE0 = 0x18,
    GE_CLIPENABLE = 0x1C, GE_CULLFACEENABLE = 0x1D, GE_TEXTUREMAPENABLE = 0x1E,
    GE_FOGENABLE = 0x1F, GE_DITHERENABLE = 0x20, GE_ALPHABLENDENABLE = 0x21,
    GE_ALPHATESTENABLE = 0x22, GE_ZTESTENABLE = 0x23, GE_STENCILTESTENABLE = 0x24,
    GE_ANTIALIASENABLE = 0x25, GE_PATCHCULLENABLE = 0x26,
    GE_COLORTESTENABLE = 0x27, GE_LOGICOPENABLE = 0x28,
    GE_MORPHWEIGHT0 = 0x2C,
    GE_PATCHDIVISION = 0x36, GE_PATCHPRIMITIVE = 0x37, GE_PATCHFACING = 0x38,
    GE_WORLDMATRIXNUMBER = 0x3A, GE_WORLDMATRIXDATA = 0x3B,
    GE_VIEWMATRIXNUMBER  = 0x3C, GE_VIEWMATRIXDATA  = 0x3D,
    GE_PROJMATRIXNUMBER  = 0x3E, GE_PROJMATRIXDATA  = 0x3F,
    GE_TGENMATRIXNUMBER = 0x40, GE_TGENMATRIXDATA = 0x41,
    GE_VIEWPORTXSCALE = 0x42, GE_VIEWPORTYSCALE = 0x43, GE_VIEWPORTZSCALE = 0x44,
    GE_VIEWPORTXCENTER = 0x45, GE_VIEWPORTYCENTER = 0x46, GE_VIEWPORTZCENTER = 0x47,
    GE_TEXSCALEU = 0x48, GE_TEXSCALEV = 0x49, GE_TEXOFFSETU = 0x4A, GE_TEXOFFSETV = 0x4B,
    GE_OFFSETX = 0x4C, GE_OFFSETY = 0x4D,
    GE_SHADEMODE = 0x50, GE_REVERSENORMAL = 0x51, GE_MATERIALUPDATE = 0x53,
    GE_MATERIALEMISSIVE = 0x54, GE_MATERIALAMBIENT = 0x55, GE_MATERIALDIFFUSE = 0x56,
    GE_MATERIALSPECULAR = 0x57, GE_MATERIALALPHA = 0x58, GE_MATERIALSPECULARCOEF = 0x5B,
    GE_AMBIENTCOLOR = 0x5C, GE_AMBIENTALPHA = 0x5D, GE_LIGHTMODE = 0x5E,
    GE_LIGHTTYPE0 = 0x5F,                       /* ..0x62 */
    GE_LX0 = 0x63, GE_LDX0 = 0x6F, GE_LKA0 = 0x7B,   /* pos / dir / attenuation, 12 each */
    GE_LKS0 = 0x87, GE_LKO0 = 0x8B,                  /* spot exponent / cutoff, 4 each */
    GE_LAC0 = 0x8F,                                  /* light colours amb/diff/spec ×4 = 12 */
    GE_CULL = 0x9B,
    GE_FRAMEBUFPTR = 0x9C, GE_FRAMEBUFWIDTH = 0x9D, GE_ZBUFPTR = 0x9E, GE_ZBUFWIDTH = 0x9F,
    GE_TEXADDR0 = 0xA0, GE_TEXBUFWIDTH0 = 0xA8,
    GE_CLUTADDR = 0xB0, GE_CLUTADDRUPPER = 0xB1,
    GE_TEXSIZE0 = 0xB8,
    GE_TEXMAPMODE = 0xC0, GE_TEXSHADELS = 0xC1, GE_TEXMODE = 0xC2, GE_TEXFORMAT = 0xC3,
    GE_LOADCLUT = 0xC4, GE_CLUTFORMAT = 0xC5, GE_TEXFILTER = 0xC6, GE_TEXWRAP = 0xC7,
    GE_TEXLEVEL = 0xC8, GE_TEXFUNC = 0xC9, GE_TEXENVCOLOR = 0xCA,
    GE_TEXFLUSH = 0xCB, GE_TEXSYNC = 0xCC,
    GE_FOG1 = 0xCD, GE_FOG2 = 0xCE, GE_FOGCOLOR = 0xCF, GE_TEXLODSLOPE = 0xD0,
    GE_FRAMEBUFPIXFORMAT = 0xD2, GE_CLEARMODE = 0xD3,
    GE_SCISSOR1 = 0xD4, GE_SCISSOR2 = 0xD5,
    GE_MINZ = 0xD6, GE_MAXZ = 0xD7,
    GE_COLORTEST = 0xD8, GE_COLORREF = 0xD9, GE_COLORTESTMASK = 0xDA,
    GE_ALPHATEST = 0xDB, GE_STENCILTEST = 0xDC, GE_STENCILOP = 0xDD, GE_ZTEST = 0xDE,
    GE_BLENDMODE = 0xDF, GE_BLENDFIXEDA = 0xE0, GE_BLENDFIXEDB = 0xE1,
    GE_DITH0 = 0xE2, GE_DITH1 = 0xE3, GE_DITH2 = 0xE4, GE_DITH3 = 0xE5,
    GE_LOGICOP = 0xE6, GE_ZWRITEDISABLE = 0xE7,
    GE_MASKRGB = 0xE8, GE_MASKALPHA = 0xE9,
    GE_TRANSFERSRC = 0xB2, GE_TRANSFERSRCW = 0xB3,
    GE_TRANSFERDST = 0xB4, GE_TRANSFERDSTW = 0xB5,
    GE_TRANSFERSTART = 0xEA, GE_TRANSFERSRCPOS = 0xEB,
    GE_TRANSFERDSTPOS = 0xEC, GE_TRANSFERSIZE = 0xEE,
    GE_VSCX = 0xF0, GE_VSCY = 0xF1, GE_VSCZ = 0xF2,
    GE_VTCS = 0xF3, GE_VTCT = 0xF4, GE_VTCQ = 0xF5,
    GE_VCV = 0xF6, GE_VAP = 0xF7, GE_VFC = 0xF8, GE_VSCV = 0xF9,
};

/* GeState now lives in ge_shared.h (shared with the optional GPU backend). */
static GeState ge;
/* CLUT loads seen, for ge_clut_load_extent. Process-lifetime counters, like PPSSPP's clutTotalBytes_ and
 * clutMaxBytes_ (never reset), kept outside GeState so the capture format and its size check stay as
 * they are: a capture replay or snapshot restore does not reset them, and a run that has seen no
 * GE_LOADCLUT reads (0, 0), for which nk_texrepl_clut_identity hashes the entries the format can index. */
static uint32_t s_clut_last_bytes, s_clut_max_bytes;
/* Bumped whenever GE state may change (every list command, init, replay restore); state
 * derived from registers and cached between commands is keyed on it (light_consts). */
static uint32_t s_ge_state_serial;
static uint32_t s_ge_command[256];
/* The projection matrix as sceGeGetMtx reads it back, 24-bit words. Its 17th and later data words
 * wrap to the first cells here, while the matrix the GE draws with (ge.proj) drops them. */
static uint32_t s_ge_proj_readback[16];
static int s_ge_inited = 0;
static GeCpuProfileStats s_cpu_profile_stats;
static int s_cpu_profile = -1;
static int s_primitive_profile = -1;
static int s_primitive_profile_calibration;
static uint64_t s_primitive_profile_vertex_counter;
static uint64_t s_primitive_profile_triangle_counter;
#ifdef SR_GE_FRONTEND_PROFILE
static uint64_t s_primitive_profile_draw_counter;
#endif
static int s_primitive_profile_counting;
static int s_primitive_profile_through;
static int s_primitive_profile_pending_phase = -1;
static uint64_t s_primitive_profile_pending_started;
static uint64_t s_primitive_profile_total_pending_started;
static int s_primitive_profile_current_phase = -1;
static void ge_transition_trace_sync_written(void);   /* defined with the transition-trace block */
static void ge_transition_trace_configure(void);      /* defined with the transition-trace block */
static int s_tr_enabled;   /* tentative: defined with initializer in the transition-trace block */

static uint64_t primitive_profile_timer_overhead(void) {
    enum { CALIBRATION_PAIRS = 256 };
    volatile uint64_t sink = 0;
    uint64_t total = 0;
    for (int i = 0; i < CALIBRATION_PAIRS; i++) {
        uint64_t begin = SR_HOST_CLOCK();
        uint64_t end = SR_HOST_CLOCK();
        sink += end - begin;
        total += end - begin;
    }
    (void)sink;
    return total / CALIBRATION_PAIRS;
}

static void primitive_profile_configure(void) {
    if (s_primitive_profile >= 0) return;
    const char *value = getenv("SR_GE_PRIM_PROFILE");
    s_primitive_profile = value && value[0] && strcmp(value, "0") != 0;
    s_cpu_profile_stats.primitive_profile_enabled = s_primitive_profile;
    if (!s_primitive_profile) return;

    const char *calibration = getenv("SR_GE_PRIM_CALIBRATION");
    s_primitive_profile_calibration = calibration && calibration[0] && strcmp(calibration, "0") != 0;
    s_cpu_profile_stats.primitive_profile_calibration_enabled = s_primitive_profile_calibration;

    uint32_t stride = 512u;
    const char *stride_value = getenv("SR_GE_PRIM_PROFILE_STRIDE");
    if (stride_value && stride_value[0]) {
        char *end = NULL;
        unsigned long parsed = strtoul(stride_value, &end, 10);
        if (end != stride_value && *end == '\0' && parsed >= 1ul && parsed <= (1ul << 20))
            stride = (uint32_t)parsed;
    }
    s_cpu_profile_stats.primitive_profile_stride = stride;
    s_cpu_profile_stats.primitive_profile_timer_pair_ns = primitive_profile_timer_overhead();
}

static void ge_cpu_profile_configure(void) {
    if (s_cpu_profile >= 0) return;
    const char *ge_value = getenv("SR_GE_CPU_PROFILE");
    const char *gpu_value = getenv("SR_GPU_CPU_PROFILE");
    s_cpu_profile = ((ge_value && ge_value[0] && strcmp(ge_value, "0") != 0) ||
                     (gpu_value && gpu_value[0] && strcmp(gpu_value, "0") != 0));
    s_cpu_profile_stats.enabled = s_cpu_profile;
    primitive_profile_configure();
}

static uint64_t ge_cpu_profile_begin(void) {
    ge_cpu_profile_configure();
    return s_cpu_profile ? SR_HOST_CLOCK() : 0;
}

static void ge_cpu_profile_end(GeCpuPhase phase, uint64_t started) {
    if (!s_cpu_profile) return;
    s_cpu_profile_stats.phase[phase].calls++;
    s_cpu_profile_stats.phase[phase].ns += SR_HOST_CLOCK() - started;
}

static void primitive_profile_end_stats(GeCpuPhaseStats *stats, uint64_t started) {
    if (!s_primitive_profile || !stats || !started) return;
    uint64_t elapsed = SR_HOST_CLOCK() - started;
    uint64_t overhead = s_cpu_profile_stats.primitive_profile_timer_pair_ns;
    if (elapsed > overhead) elapsed -= overhead;
    else elapsed = 0;
    stats->calls++;
    stats->ns += elapsed;
}

/* Keep the empty-control interval raw: unlike frontend phase estimates, its
 * purpose is to include the timestamp pair itself. */
static void primitive_profile_end_control(uint64_t started) {
    if (!s_primitive_profile || !started) return;
    GeCpuPhaseStats *stats = &s_cpu_profile_stats.primitive_profile_empty_control;
    stats->calls++;
    stats->ns += SR_HOST_CLOCK() - started;
}

static void primitive_profile_end(GePrimitiveProfilePhase phase, uint64_t started) {
    primitive_profile_end_stats(&s_cpu_profile_stats.primitive_profile_phase[phase], started);
}

#ifdef SR_GE_FRONTEND_PROFILE
static uint64_t primitive_profile_draw_setup_begin(void) {
    if (!s_primitive_profile) return 0;
    uint32_t stride = s_cpu_profile_stats.primitive_profile_stride;
    uint64_t ordinal = s_primitive_profile_draw_counter++;
    if (!stride || (ordinal % stride) != 0) return 0;
    return SR_HOST_CLOCK();
}

static void primitive_profile_draw_setup_end(uint64_t started) {
    primitive_profile_end_stats(&s_cpu_profile_stats.primitive_profile_draw_setup, started);
}

static void primitive_profile_note_assembly(void) {
    if (s_primitive_profile)
        s_cpu_profile_stats.primitive_profile_assembly_eligible++;
}
#endif

/* The sampled-total timer starts after the sparse claim and ends before the
 * raster/GPU hook, so it is one non-overlapping outer frontend interval. */
static void primitive_profile_finish_total(void) {
    if (!s_primitive_profile_calibration || !s_primitive_profile_total_pending_started) return;
    primitive_profile_end_stats(&s_cpu_profile_stats.primitive_profile_sampled_total,
                                s_primitive_profile_total_pending_started);
    s_primitive_profile_total_pending_started = 0;
}

/* Claim one sparse vertex event.  The first three sparse slots rotate through
 * fetch/decode, transform and lighting, so no phase gets a timer on every
 * vertex.  A through-mode vertex has only the fetch/decode phase. */
static int primitive_profile_claim_vertex(void) {
    if (!s_primitive_profile || !s_primitive_profile_counting) return -1;
    uint64_t ordinal = s_primitive_profile_vertex_counter++;
    uint32_t stride = s_cpu_profile_stats.primitive_profile_stride;
    if (!stride || (ordinal % stride) != 0) return -1;
    /* Empty control: selection plus the same timestamp/stat accounting, with
     * no vertex or triangle frontend work in the interval. */
    uint64_t control_started = s_primitive_profile_calibration ? SR_HOST_CLOCK() : 0;
    int slot = (int)((ordinal / stride) % 3u);
    int phase;
    if (s_primitive_profile_through)
        phase = slot == 0 ? GE_PRIM_PROFILE_VERTEX_FETCH_DECODE : -1;
    else if (slot == 0) phase = GE_PRIM_PROFILE_VERTEX_FETCH_DECODE;
    else if (slot == 1) phase = GE_PRIM_PROFILE_TRANSFORM;
    else phase = GE_PRIM_PROFILE_LIGHTING;
    if (control_started)
        primitive_profile_end_control(control_started);
    return phase;
}

/* Return a rotating sparse slot for a triangle candidate.  Slot zero is
 * clipping/acceptance and slot one is post-acceptance assembly. */
static int primitive_profile_claim_triangle(void) {
    if (!s_primitive_profile || !s_primitive_profile_counting) return -1;
    uint64_t ordinal = s_primitive_profile_triangle_counter++;
    uint32_t stride = s_cpu_profile_stats.primitive_profile_stride;
    if (!stride || (ordinal % stride) != 0) return -1;
    uint64_t control_started = s_primitive_profile_calibration ? SR_HOST_CLOCK() : 0;
    int slot = (int)((ordinal / stride) & 1u);
    if (control_started) {
        primitive_profile_end_control(control_started);
        s_primitive_profile_total_pending_started = SR_HOST_CLOCK();
    }
    return slot;
}

static void primitive_profile_finish_fetch(void) {
    if (s_primitive_profile_pending_phase != GE_PRIM_PROFILE_VERTEX_FETCH_DECODE) return;
    primitive_profile_end(GE_PRIM_PROFILE_VERTEX_FETCH_DECODE,
                          s_primitive_profile_pending_started);
    s_primitive_profile_pending_phase = -1;
    s_primitive_profile_pending_started = 0;
}

static void primitive_profile_clear_vertex_pending(void) {
    s_primitive_profile_pending_phase = -1;
    s_primitive_profile_pending_started = 0;
}

static void primitive_profile_clear_pending(void) {
    primitive_profile_clear_vertex_pending();
    s_primitive_profile_total_pending_started = 0;
}

void ge_cpu_profile_reset(void) {
    s_cpu_profile = -1;
    s_primitive_profile = -1;
    s_primitive_profile_calibration = 0;
    s_primitive_profile_vertex_counter = 0;
    s_primitive_profile_triangle_counter = 0;
#ifdef SR_GE_FRONTEND_PROFILE
    s_primitive_profile_draw_counter = 0;
#endif
    s_primitive_profile_counting = 0;
    s_primitive_profile_through = 0;
    s_primitive_profile_pending_phase = -1;
    s_primitive_profile_pending_started = 0;
    s_primitive_profile_total_pending_started = 0;
    s_primitive_profile_current_phase = -1;
    memset(&s_cpu_profile_stats, 0, sizeof(s_cpu_profile_stats));
    ge_cpu_profile_configure();
}

void ge_cpu_profile_get(GeCpuProfileStats *out) {
    if (out) *out = s_cpu_profile_stats;
}

/* ---- Profile consistency (ge_cpu_profile_validate) ----
 * Every relation below is one the producers in this file establish by construction; the
 * comment above each check names them.  Sums carry an `exceeds` flag instead of wrapping:
 * parts that add up past UINT64_MAX can never equal or stay within a counter, while a bound
 * that exceeds UINT64_MAX holds for every counter. */
typedef struct GeProfileSum { uint64_t value; int exceeds; } GeProfileSum;

static void ge_profile_sum_add(GeProfileSum *sum, uint64_t value) {
    if (sum->exceeds || value > UINT64_MAX - sum->value) sum->exceeds = 1;
    else sum->value += value;
}

static GeProfileSum ge_profile_sum2(uint64_t a, uint64_t b) {
    GeProfileSum sum = { 0, 0 };
    ge_profile_sum_add(&sum, a);
    ge_profile_sum_add(&sum, b);
    return sum;
}

static int ge_profile_sum_eq(GeProfileSum sum, uint64_t value) {
    return !sum.exceeds && sum.value == value;
}

static int ge_profile_sum_le(GeProfileSum sum, uint64_t value) {
    return !sum.exceeds && sum.value <= value;
}

/* Two sums past UINT64_MAX cannot be shown equal, so that also fails. */
static int ge_profile_sums_equal(GeProfileSum a, GeProfileSum b) {
    return !a.exceeds && !b.exceeds && a.value == b.value;
}

static int ge_profile_within(uint64_t value, GeProfileSum bound) {
    return bound.exceeds || value <= bound.value;
}

typedef struct GeProfileVerdict {
    uint32_t failed;
    char *detail;
    size_t detail_size;
} GeProfileVerdict;

/* Checks run in GeProfileCheck order, so the first failure is the lowest-numbered one.
 * Returns 1 when the caller should describe this failure in the detail buffer. */
static int ge_profile_fail(GeProfileVerdict *v, GeProfileCheck check) {
    int first = v->failed == 0;
    v->failed |= GE_PROFILE_CHECK_MASK(check);
    return first && v->detail && v->detail_size;
}

static const char *const s_ge_profile_check_names[] = {
    "phase_nesting", "phase_calls", "command_bound", "primitive_types", "profile_agreement",
    "submitted_split", "triangle_mode_split", "reference_split", "use_split",
    "references_cover_uses", "reject_bound", "decode_split", "decode_coverage",
    "triangle_decisions", "sample_bound", "calibration_bound",
};
_Static_assert(sizeof(s_ge_profile_check_names) / sizeof(s_ge_profile_check_names[0]) ==
               GE_PROFILE_CHECK_COUNT, "one name per GeProfileCheck");
/* < 32 so GE_PROFILE_CHECK_MASK(GE_PROFILE_CHECK_COUNT) - 1 (every bit) is defined. */
_Static_assert(GE_PROFILE_CHECK_COUNT < 32, "GeProfileCheck must fit the uint32_t mask");

const char *ge_profile_check_name(GeProfileCheck check) {
    return (unsigned)check < GE_PROFILE_CHECK_COUNT ? s_ge_profile_check_names[check] : "unknown";
}

uint32_t ge_cpu_profile_validate(const GeCpuProfileStats *s, char *detail, size_t detail_size) {
    GeProfileVerdict v = { 0, detail, detail_size };
    if (detail && detail_size) detail[0] = '\0';
    if (!s) {
        if (detail && detail_size) snprintf(detail, detail_size, "no profile snapshot");
        return GE_PROFILE_CHECK_MASK(GE_PROFILE_CHECK_COUNT) - 1u;
    }
    const int coarse = s->enabled != 0;
    const int sparse = s->primitive_profile_enabled != 0;

    if (coarse) {
        const GeCpuPhaseStats *p = s->phase;
        /* ge_run_list adds total - nested to command_dispatch, where nested is the
         * primitive/block/clut/flush time timed inside that list (a nested list run can only
         * leave slack).  gpu_hook is timed only in raster_tri, draw_line_vtx, draw_point_vtx
         * and fill_sprite, which run only inside a GE_PRIM or patch primitive interval. */
        GeProfileSum nested = { 0, 0 };
        ge_profile_sum_add(&nested, p[GE_CPU_COMMAND_DISPATCH].ns);
        ge_profile_sum_add(&nested, p[GE_CPU_PRIMITIVE].ns);
        ge_profile_sum_add(&nested, p[GE_CPU_BLOCK_TRANSFER].ns);
        ge_profile_sum_add(&nested, p[GE_CPU_CLUT_LOAD].ns);
        ge_profile_sum_add(&nested, p[GE_CPU_FLUSH].ns);
        if (!ge_profile_sum_le(nested, p[GE_CPU_LIST_TOTAL].ns) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_PHASE_NESTING))
            snprintf(detail, detail_size, "phase_nesting: command_dispatch+primitive+block_transfer"
                     "+clut_load+flush ns exceed list_total ns=%" PRIu64, p[GE_CPU_LIST_TOTAL].ns);
        if (p[GE_CPU_GPU_HOOK].ns > p[GE_CPU_PRIMITIVE].ns &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_PHASE_NESTING))
            snprintf(detail, detail_size, "phase_nesting: gpu_hook ns=%" PRIu64 " > primitive ns=%"
                     PRIu64, p[GE_CPU_GPU_HOOK].ns, p[GE_CPU_PRIMITIVE].ns);

        /* Each list run ends list_total and command_dispatch together; each GE_PRIM, patch,
         * TRANSFERSTART and listend flush ends its phase once and counts its event under the
         * same gate; an invalid LOADCLUT span ends clut_load without counting a load. */
        if ((p[GE_CPU_LIST_TOTAL].calls != p[GE_CPU_COMMAND_DISPATCH].calls ||
             p[GE_CPU_PRIMITIVE].calls != s->primitive_commands ||
             p[GE_CPU_BLOCK_TRANSFER].calls != s->block_transfers ||
             p[GE_CPU_FLUSH].calls != s->flushes ||
             p[GE_CPU_CLUT_LOAD].calls < s->clut_loads) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_PHASE_CALLS))
            snprintf(detail, detail_size, "phase_calls: list=%" PRIu64 " command_dispatch=%" PRIu64
                     " primitive=%" PRIu64 "/%" PRIu64 " block_transfer=%" PRIu64 "/%" PRIu64
                     " clut_load=%" PRIu64 "/%" PRIu64 " flush=%" PRIu64 "/%" PRIu64
                     " (calls/events)",
                     p[GE_CPU_LIST_TOTAL].calls, p[GE_CPU_COMMAND_DISPATCH].calls,
                     p[GE_CPU_PRIMITIVE].calls, s->primitive_commands,
                     p[GE_CPU_BLOCK_TRANSFER].calls, s->block_transfers,
                     p[GE_CPU_CLUT_LOAD].calls, s->clut_loads, p[GE_CPU_FLUSH].calls, s->flushes);

        /* The walker counts every command word once and at most one of these kinds per word. */
        GeProfileSum kinds = ge_profile_sum2(s->primitive_commands, s->block_transfers);
        ge_profile_sum_add(&kinds, s->clut_loads);
        ge_profile_sum_add(&kinds, s->flushes);
        if (!ge_profile_sum_le(kinds, s->commands) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_COMMAND_BOUND))
            snprintf(detail, detail_size, "command_bound: primitive=%" PRIu64 " block_transfer=%"
                     PRIu64 " clut_load=%" PRIu64 " flush=%" PRIu64 " exceed commands=%" PRIu64,
                     s->primitive_commands, s->block_transfers, s->clut_loads, s->flushes,
                     s->commands);

        /* draw_prim counts primitive_type[]; the GE_PRIM and patch cases count
         * primitive_commands.  A patch has no type slot, and the sparse profile counts
         * patches, so with both profiles on the relation is exact. */
        GeProfileSum types = { 0, 0 };
        for (unsigned i = 0; i < 8; i++) ge_profile_sum_add(&types, s->primitive_type[i]);
        if (sparse) ge_profile_sum_add(&types, s->primitive_profile_patch_commands);
        if (!(sparse ? ge_profile_sum_eq(types, s->primitive_commands)
                     : ge_profile_sum_le(types, s->primitive_commands)) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_PRIMITIVE_TYPES))
            snprintf(detail, detail_size, "primitive_types: primitive_type[]%s %s primitive_commands=%"
                     PRIu64, sparse ? "+patch_commands" : "", sparse ? "!=" : "exceed",
                     s->primitive_commands);
    }

    if (coarse && sparse) {
        /* draw_prim's coarse block and primitive_profile_note_draw count the same draw with
         * the same type and the same per-type decode-use formula, strip cache included. */
        int agree = s->vertex_decode_uses == s->primitive_profile_vertices &&
                    s->strip_vertices_reused == s->primitive_profile_strip_cache_hits;
        for (unsigned i = 0; i < 8; i++)
            if (s->primitive_type[i] != s->primitive_profile_commands[i]) agree = 0;
        if (!agree && ge_profile_fail(&v, GE_PROFILE_CHECK_PROFILE_AGREEMENT))
            snprintf(detail, detail_size, "profile_agreement: vertex_decode_uses=%" PRIu64
                     " vs vertices=%" PRIu64 ", strip_vertices_reused=%" PRIu64
                     " vs strip_cache_hits=%" PRIu64 ", or a per-type draw count differs",
                     s->vertex_decode_uses, s->primitive_profile_vertices,
                     s->strip_vertices_reused, s->primitive_profile_strip_cache_hits);
    }

    if (sparse) {
        /* primitive_profile_note_draw counts every draw's pre-clip primitives in submitted[]
         * and the same number in exactly one of non-triangle primitives (types 0-2, 6) or
         * triangle candidates (types 3-5). A type 7 counts as the type it goes on with
         * (prim_resume); with none it submits nothing. */
        GeProfileSum submitted = { 0, 0 };
        for (unsigned i = 0; i < 8; i++)
            ge_profile_sum_add(&submitted, s->primitive_profile_submitted[i]);
        if (!ge_profile_sums_equal(submitted,
                                   ge_profile_sum2(s->primitive_profile_non_triangle_primitives,
                                                   s->primitive_profile_triangle_candidates)) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_SUBMITTED_SPLIT))
            snprintf(detail, detail_size, "submitted_split: submitted[] != non_triangle_primitives=%"
                     PRIu64 " + triangle_candidates=%" PRIu64,
                     s->primitive_profile_non_triangle_primitives,
                     s->primitive_profile_triangle_candidates);

        /* note_draw adds a draw's triangles to exactly one of the through or transform
         * candidates (by vf->through); neither population bounds the other. */
        if (!ge_profile_sum_eq(ge_profile_sum2(s->primitive_profile_through_triangle_candidates,
                                               s->primitive_profile_transform_triangle_candidates),
                               s->primitive_profile_triangle_candidates) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_TRIANGLE_MODE_SPLIT))
            snprintf(detail, detail_size, "triangle_mode_split: through=%" PRIu64 " + transform=%"
                     PRIu64 " != triangle_candidates=%" PRIu64,
                     s->primitive_profile_through_triangle_candidates,
                     s->primitive_profile_transform_triangle_candidates,
                     s->primitive_profile_triangle_candidates);

        /* note_draw adds a draw's references to the total and to exactly one split. */
        if (!ge_profile_sum_eq(ge_profile_sum2(s->primitive_profile_triangle_vertex_references,
                                               s->primitive_profile_non_triangle_vertex_references),
                               s->primitive_profile_vertex_references) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_REFERENCE_SPLIT))
            snprintf(detail, detail_size, "reference_split: triangle=%" PRIu64 " + non_triangle=%"
                     PRIu64 " != vertex_references=%" PRIu64,
                     s->primitive_profile_triangle_vertex_references,
                     s->primitive_profile_non_triangle_vertex_references,
                     s->primitive_profile_vertex_references);

        /* note_draw adds a draw's decoder uses to primitive_profile_vertices, to exactly one
         * of the triangle/non-triangle and through/transform splits, and, for a transform
         * draw, to transform_vertices as well. */
        if ((!ge_profile_sum_eq(ge_profile_sum2(s->primitive_profile_triangle_vertex_uses,
                                                s->primitive_profile_non_triangle_vertex_uses),
                                s->primitive_profile_vertices) ||
             !ge_profile_sum_eq(ge_profile_sum2(s->primitive_profile_through_vertex_uses,
                                                s->primitive_profile_transform_vertex_uses),
                                s->primitive_profile_vertices) ||
             s->primitive_profile_transform_vertices != s->primitive_profile_transform_vertex_uses) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_USE_SPLIT))
            snprintf(detail, detail_size, "use_split: vertices=%" PRIu64 " triangle=%" PRIu64
                     " non_triangle=%" PRIu64 " through=%" PRIu64 " transform=%" PRIu64
                     " transform_vertices=%" PRIu64, s->primitive_profile_vertices,
                     s->primitive_profile_triangle_vertex_uses,
                     s->primitive_profile_non_triangle_vertex_uses,
                     s->primitive_profile_through_vertex_uses,
                     s->primitive_profile_transform_vertex_uses,
                     s->primitive_profile_transform_vertices);

        /* primitive_profile_vertices is note_draw's decoder-use total (the replay prints it as
         * vertex_uses), not the decoded count.  Uses equal references for every type except
         * a cached strip (count >= 3), where count uses cover 3 * (count - 2) references. */
        if (s->primitive_profile_vertices > s->primitive_profile_vertex_references &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_REFERENCES_COVER_USES))
            snprintf(detail, detail_size, "references_cover_uses: vertices=%" PRIu64
                     " > vertex_references=%" PRIu64, s->primitive_profile_vertices,
                     s->primitive_profile_vertex_references);

        /* project_point_vtx counts a reject per dropped vertex; only transform-mode points and
         * sprite corners (non-triangle references) reach it. */
        if (s->primitive_profile_vertex_rejects > s->primitive_profile_non_triangle_vertex_references &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_REJECT_BOUND))
            snprintf(detail, detail_size, "reject_bound: vertex_rejects=%" PRIu64
                     " > non_triangle_vertex_references=%" PRIu64,
                     s->primitive_profile_vertex_rejects,
                     s->primitive_profile_non_triangle_vertex_references);

        /* load_vtx and transform_vtx_clip each count a decode with its mode counter. */
        if (!ge_profile_sum_eq(ge_profile_sum2(s->primitive_profile_actual_through_vertices,
                                               s->primitive_profile_actual_transformed_vertices),
                               s->primitive_profile_actual_decoded_vertices) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_DECODE_SPLIT))
            snprintf(detail, detail_size, "decode_split: through=%" PRIu64 " + transformed=%" PRIu64
                     " != decoded=%" PRIu64, s->primitive_profile_actual_through_vertices,
                     s->primitive_profile_actual_transformed_vertices,
                     s->primitive_profile_actual_decoded_vertices);

        /* draw_prim decodes every through-mode use exactly once.  In transform mode a
         * triangle use the vertex cache serves decodes nothing, and otherwise it skips only
         * the second corner of a sprite whose first corner project_point_vtx rejected, so each
         * missing decode is a cache hit or has its own reject. */
        {
            uint64_t through_uses = s->primitive_profile_through_vertex_uses;
            uint64_t transform_uses = s->primitive_profile_transform_vertex_uses;
            uint64_t transformed = s->primitive_profile_actual_transformed_vertices;
            uint64_t hits = s->primitive_profile_vertex_cache_hits;
            /* note_draw adds every use to primitive_profile_vertices and to the fetch/decode
             * eligible population, and a cache hit takes itself out of the eligible ones (lit
             * draws' lighting included), so eligible + hits is the uses exactly. */
            uint64_t fetch_eligible =
                s->primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE];
            if ((s->primitive_profile_actual_through_vertices != through_uses ||
                 transformed > transform_uses ||
                 hits > transform_uses - transformed ||
                 transform_uses - transformed - hits > s->primitive_profile_vertex_rejects ||
                 !ge_profile_sum_eq(ge_profile_sum2(fetch_eligible, hits),
                                    s->primitive_profile_vertices) ||
                 s->primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING] >
                     s->primitive_profile_eligible[GE_PRIM_PROFILE_TRANSFORM]) &&
                ge_profile_fail(&v, GE_PROFILE_CHECK_DECODE_COVERAGE))
                snprintf(detail, detail_size, "decode_coverage: through decoded=%" PRIu64
                         " uses=%" PRIu64 ", transform decoded=%" PRIu64 " uses=%" PRIu64
                         " vertex_cache_hits=%" PRIu64 " rejects=%" PRIu64
                         " fetch_eligible=%" PRIu64 " vertices=%" PRIu64,
                         s->primitive_profile_actual_through_vertices, through_uses, transformed,
                         transform_uses, hits, s->primitive_profile_vertex_rejects,
                         fetch_eligible, s->primitive_profile_vertices);
        }

        /* draw_prim's transform triangle loop records one acceptance verdict per candidate
         * note_draw counted; through-mode triangles get no verdict. */
        {
            GeProfileSum decided = ge_profile_sum2(s->primitive_profile_transform_triangles_drawn,
                                                   s->primitive_profile_transform_triangles_clipped);
            ge_profile_sum_add(&decided, s->primitive_profile_transform_triangles_rejected);
            if (!ge_profile_sum_eq(decided, s->primitive_profile_transform_triangle_candidates) &&
                ge_profile_fail(&v, GE_PROFILE_CHECK_TRIANGLE_DECISIONS))
                snprintf(detail, detail_size, "triangle_decisions: drawn=%" PRIu64 " + clipped=%"
                         PRIu64 " + rejected=%" PRIu64 " != transform_triangle_candidates=%" PRIu64,
                         s->primitive_profile_transform_triangles_drawn,
                         s->primitive_profile_transform_triangles_clipped,
                         s->primitive_profile_transform_triangles_rejected,
                         s->primitive_profile_transform_triangle_candidates);
        }

        /* A sparse sample is claimed per decode or triangle candidate and timed in at most
         * one phase, which note_draw counted as eligible for that draw (lighting only when
         * the draw had lighting enabled); draw setup samples one draw per stride. */
        {
            int over = s->primitive_profile_draw_setup.calls > s->primitive_profile_draw_setup_eligible;
            unsigned bad = GE_PRIM_PROFILE_PHASE_COUNT;
            for (unsigned i = 0; i < GE_PRIM_PROFILE_PHASE_COUNT; i++)
                if (s->primitive_profile_phase[i].calls > s->primitive_profile_eligible[i]) {
                    over = 1;
                    if (bad == GE_PRIM_PROFILE_PHASE_COUNT) bad = i;
                }
            if (over && ge_profile_fail(&v, GE_PROFILE_CHECK_SAMPLE_BOUND)) {
                if (bad < GE_PRIM_PROFILE_PHASE_COUNT)
                    snprintf(detail, detail_size, "sample_bound: phase %u calls=%" PRIu64
                             " > eligible=%" PRIu64, bad, s->primitive_profile_phase[bad].calls,
                             s->primitive_profile_eligible[bad]);
                else
                    snprintf(detail, detail_size, "sample_bound: draw_setup calls=%" PRIu64
                             " > eligible=%" PRIu64, s->primitive_profile_draw_setup.calls,
                             s->primitive_profile_draw_setup_eligible);
            }
        }

        /* With calibration, a sampled triangle claim ends one empty-control interval and may
         * start one sampled-total interval; a sampled vertex claim ends one control interval.
         * Claims happen once per decode and once per triangle candidate. */
        if ((s->primitive_profile_sampled_total.calls > s->primitive_profile_triangle_candidates ||
             !ge_profile_within(s->primitive_profile_empty_control.calls,
                                ge_profile_sum2(s->primitive_profile_actual_decoded_vertices,
                                                s->primitive_profile_triangle_candidates))) &&
            ge_profile_fail(&v, GE_PROFILE_CHECK_CALIBRATION_BOUND))
            snprintf(detail, detail_size, "calibration_bound: sampled_total calls=%" PRIu64
                     " empty_control calls=%" PRIu64 " for decoded=%" PRIu64
                     " triangle_candidates=%" PRIu64, s->primitive_profile_sampled_total.calls,
                     s->primitive_profile_empty_control.calls,
                     s->primitive_profile_actual_decoded_vertices,
                     s->primitive_profile_triangle_candidates);
    }
    return v.failed;
}

uint32_t g_ge_stall_addr = 0;
/* SIGNAL list control. A SIGNAL whose behaviour is JUMP, CALL or RET (0x10..0x16) and the END
 * after it are a jump, call or return the GE driver makes in software: its interrupt handler
 * saves the caller on the list's own stack, which holds as many entries as the numStacks the
 * list was enqueued with (uofw src/kd/ge/ge.c _sceGeListInterrupt and _sceGeListEnQueue;
 * behaviour only, no code copied). The callee starts with an empty hardware CALL stack, so
 * s_hw_floor is the depth its RET cannot pop below; a SIGNAL RET restores the caller's list
 * address, offset, base and hardware CALL depth. */
#define GE_SIGNAL_STACK_CAPACITY 256u   /* sceGeListEnQueue refuses numStacks >= 256 */
/* The hardware CALL stack holds two callers. A CALL with both in use does nothing: the list goes
 * on at the word after it, and the next RET returns from the second CALL (#5688, recorded on a
 * PSP by pspautotests tests/gpu/callstack/depth). Every SIGNAL CALL frame starts with an empty
 * stack of its own, so the storage holds one for the list and one for each frame. */
#define GE_CALL_DEPTH 2
#define GE_CALL_STACK_CAPACITY (GE_CALL_DEPTH * (GE_SIGNAL_STACK_CAPACITY + 1u))
static uint32_t s_stack_pc[GE_CALL_STACK_CAPACITY], s_stack_offset[GE_CALL_STACK_CAPACITY];
static int s_sp = 0;
typedef struct {
    uint32_t pc, offset, base;
    int hw_sp, hw_floor;
} GeSignalFrame;
static GeSignalFrame s_sig_stack[GE_SIGNAL_STACK_CAPACITY];
static uint32_t s_sig_sp = 0;
uint32_t ge_signal_stack_depth(void) { return s_sig_sp; }
static int s_hw_floor = 0;
/* A SIGNAL whose END lies at or past the stall address waits for the resumed run: the driver's
 * interrupt reads the SIGNAL and END words together once the END has run, so the pair holds
 * across a stall (uofw _sceGeListInterrupt). */
static int s_stalled_signal = 0;
static uint32_t s_stalled_signal_op = 0;
uint32_t g_ge_signal_stack_limit = 32u;
uint32_t g_ge_signal_handler = 0u;
GeSignalState g_ge_signal_state;
static char s_ge_signal_fault[160];
/* SIGNAL HANDLER_SUSPEND and HANDLER_CONTINUE whose list has a signal callback: the calls the
 * run owes, in list order, for hle_ge.c to make once the run returns (ge_take_signal_dispatches).
 * s_ge_signal_suspended: the run stopped after the END of a dispatch it queued. */
static GeSignalDispatch s_ge_signal_dispatch[GE_SIGNAL_DISPATCH_MAX];
static unsigned s_ge_signal_dispatch_count;
static int s_ge_signal_suspended;
/* Result of the last BOUNDINGBOX, read by BJUMP (ge_bounding_box_visible). A list starts
 * with "visible", so a BJUMP before any BOUNDINGBOX falls through; the PSP's value there is
 * unmeasured. */
static int s_bbox_visible = 1;

/* Optional GPU rasterizer hooks (ge_shared.h). NULL = pure software (the GDI build
 * never registers any; the SDL3 build registers them only under SR_GPU_GE=1). */
static const GeGpuHooks *s_gpu = NULL;

/* Render-state motion tap (#2081, ge_shared.h). NULL = no listener: every site below that
 * names it is this one pointer test. */
static const GeMotionTap *s_motion_tap = NULL;

void ge_motion_tap_set(const GeMotionTap *tap) { s_motion_tap = tap; }

/* ---- widescreen Fill (#1881), the renderer layer ------------------------------------------
 * Fill shows more of the 3D scene to the left and right of the PSP's picture. The authentic
 * frame is never touched: each display framebuffer gets a host-only wing canvas, 512x272 like
 * a target, that holds both wings. Guest x in [-D, 0) is canvas x [0, D), and guest x in
 * [480, 480 + D) is canvas x [D, 2D). ge.c alone decides which primitives reach a canvas
 * (wide_tri, wide_sprite) and moves them there by a whole-pixel shift. The software rasterizer
 * draws them through its own code with the pixel and depth accessors redirected to the canvas
 * (s_wing); a GPU backend draws them through its wing hooks. D = 0, the default, is off: no
 * canvas exists and none of this runs. */
typedef struct {
    uint32_t fb;          /* display framebuffer, in ge_fb_addr's form; 0 = free */
    int drawn;            /* a wing primitive was drawn into this canvas since it was cleared */
    int stale;            /* shown since its last clear: the next draw into its framebuffer clears it */
    uint32_t epoch;       /* changes whenever the canvas is cleared (ge_wide_epoch) */
    int fmt;              /* framebuffer format of the last software wing draw */
    uint32_t *color;      /* software canvas: raw framebuffer words, GE_WIDE_CANVAS_W per row */
    uint16_t *depth;
} GeWideSlot;
#define GE_WIDE_SLOTS 2
static GeWideSlot s_wide_slot[GE_WIDE_SLOTS];
static int s_wide_d = 0;          /* wing width in guest pixels; 0 = Fill off */
static int s_wide_last = 0;       /* slot of the display address noted last */
static uint32_t s_wide_epochs = 0; /* clears so far, the source of GeWideSlot.epoch */
static GeWideSlot *s_wing = NULL; /* the software canvas a wing pass draws into */
static int s_wing_x0, s_wing_x1;  /* canvas columns that pass may write, inclusive */
/* The strips of one whole-screen effect that have landed so far (wide_strip, #5870). */
typedef struct {
    uint32_t fb, fbw, fbfmt, zbp, zbw;
    int r, g, b, a;
    float top, bottom, z;
    uint32_t tex_addr, tex_bufw, tex_fmt, tex_wrap, tex_func, tex_env, tex_filter;
    int tex_w, tex_h, tex_swizzle;
    uint32_t clut_fmt, clut_gen;
    int clear; uint32_t clear_mode;
    int blend; uint32_t blend_mode, blend_fixa, blend_fixb;
    int atest; uint32_t atest_word;
    int stencil; uint32_t stencil_test, stencil_op;
    int ztest_on, zwrite_disable; uint32_t ztest, minz, maxz;
    int ctest; uint32_t ctest_word, ctest_ref, ctest_mask;
    int logic; uint32_t logic_op;
    int dither; int8_t dith[4][4];
    uint32_t mask_rgb; int mask_alpha;
} GeWideStripState;
static struct {
    int count;              /* number of strips in the run, or zero */
    int x0, x1;             /* screen columns it covers so far, [x0, x1) */
    GeWideStripState state; /* what every strip of it was drawn with */
    GeVtx left[2], right[2]; /* the strips at its two ends */
} s_wide_run;
#define WING_PX(x, y) ((uint32_t)(y) * GE_WIDE_CANVAS_W + (uint32_t)(x))

volatile int g_sr_vram_read_pending;

/* ---- The GE's owner thread (#4276; the contract is in ge_shared.h) --------------------------
 * ge.c holds only the flag and the gate, so every program that links it has them; the thread
 * itself is ge_thread.c's, and a program without it never sets the flag. */
int g_ge_thread_busy;
static _Thread_local int s_ge_thread_current;
static void (*s_ge_thread_wait)(GeThreadWait why);
static void (*s_ge_thread_fatal)(void);

void ge_thread_set_owner_hooks(void (*wait)(GeThreadWait why), void (*fatal)(void)) {
    s_ge_thread_wait = wait;
    s_ge_thread_fatal = fatal;
}
void ge_thread_adopt_current(void) { s_ge_thread_current = 1; }
int ge_thread_is_current(void) { return s_ge_thread_current; }

void ge_thread_gate_slow(GeThreadWait why) {
    if (!s_ge_thread_current && s_ge_thread_wait) s_ge_thread_wait(why);
}

/* Whether a CPU access to VRAM must take the checked path. While the GE thread owns the GE every
 * one must, so neither thread clears the flag then. A store of the value it holds is left out:
 * guest code on the runtime thread reads it on every VRAM access. */
static void ge_set_vram_read_pending(int pending) {
    if (g_ge_thread_busy) pending = 1;
    if (g_sr_vram_read_pending != pending) g_sr_vram_read_pending = pending;
}

void sr_vram_mark_renderer_pending(void) { ge_set_vram_read_pending(1); }

void ge_set_gpu_hooks(const GeGpuHooks *h) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    s_gpu = h;
}
const GeGpuHooks *ge_get_gpu_hooks(void) { return s_gpu; }

/* Draw observer (ge_shared.h, #2141): ge_replay --first-bad-draw replays a prefix of a
 * captured frame's draws through each renderer. NULL, the default, costs one branch per list
 * command and changes nothing. */
static GeDrawObserver s_draw_observer;
static void *s_draw_observer_ctx;
static unsigned long s_draw_observer_index;

void ge_set_draw_observer(GeDrawObserver fn, void *ctx) {
    s_draw_observer = fn;
    s_draw_observer_ctx = ctx;
    s_draw_observer_index = 0;
}
GeState *ge_state_ptr(void) { return &ge; }

void ge_clut_note_load(uint32_t bytes) {
    if (!bytes) return;   /* as PPSSPP's LoadClut: a zero-length load changes nothing */
    s_clut_last_bytes = bytes;
    if (bytes > s_clut_max_bytes) s_clut_max_bytes = bytes;
}

void ge_clut_load_extent(uint32_t *last_bytes, uint32_t *max_bytes) {
    if (last_bytes) *last_bytes = s_clut_last_bytes;
    if (max_bytes) *max_bytes = s_clut_max_bytes;
}
uint32_t ge_state_serial(void) { return s_ge_state_serial; }
void ge_state_note_external_write(void) { s_ge_state_serial++; }
static uint32_t s_ge_run_serial;
uint32_t ge_run_serial(void) { return s_ge_run_serial; }
static int s_texcache_vram;
static void texcache_written(uint32_t base, uint32_t row, uint32_t bpp, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);
void sr_gpu_vram_dirty(uint32_t addr, uint32_t bytes) {
    ge_thread_gate(GE_THREAD_WAIT_CACHE);
    if (s_texcache_vram && bytes) texcache_written(SR_PHYS(addr), bytes, 1u, 0u, 0u, bytes, 1u);
    if (s_gpu && s_gpu->vram_dirty) s_gpu->vram_dirty(addr, bytes);
}

/* ---- Movie provenance (#2111; the contract is in ge_shared.h) ------------------------------ */

static int s_movie_tracking;
static uint64_t s_movie_clock;
static SrMoviePicture s_movie_notes[SR_MOVIE_NOTES];   /* seq 0: an empty slot */

static uint32_t movie_bpp(uint32_t fmt) { return fmt == 3u ? 4u : 2u; }

/* Whether a movie address (sr_movie_address) is one of the two VRAM views that reorder bytes. */
static int movie_reordered(uint32_t at) { return sr_vram_cpu_aperture(at) && (at & 0x00200000u) != 0u; }

uint32_t sr_movie_address(uint32_t addr) {
    const uint32_t phys = SR_PHYS(addr);
    return movie_reordered(phys) ? phys : sr_vram_cpu_address(addr);
}

/* The picture's movie address and its span's length (first pixel to last), or 0 when it is not one
 * readable guest span: out of range, leaving the VRAM view it starts in, or not a GE picture. */
static int movie_span(uint32_t addr, uint32_t stride, uint32_t fmt, uint32_t width, uint32_t height,
                      uint32_t *canon, uint32_t *bytes) {
    if (fmt > 3u || !width || !height || width > stride || stride > 1024u || height > 1024u) return 0;
    const uint64_t bpp = movie_bpp(fmt), pitch = (uint64_t)stride * bpp;
    const uint64_t total = (uint64_t)(height - 1u) * pitch + (uint64_t)width * bpp;
    if (total > UINT32_MAX || !sr_inrange_n(addr, (uint32_t)total)) return 0;
    const uint32_t at = sr_movie_address(addr), last = SR_PHYS(addr) + (uint32_t)total - 1u;
    if (movie_reordered(at)) {
        if ((at ^ last) & ~0x001FFFFFu) return 0;
    } else if (sr_guest_span_hits_swizzled_vram_mirror(addr, (uint32_t)total) ||
               !sr_guest_span_readable(at, (uint32_t)total)) {
        return 0;
    }
    *canon = at;
    *bytes = (uint32_t)total;
    return 1;
}

/* `bytes` (one row, at most 4096) of guest memory at a movie address, as a guest load there reads
 * them: the host's own bytes, or `row` filled piece by piece through a reordering view. Not
 * prepared: preparing would pull GE writes held only in the GPU's image back into guest VRAM, which
 * the guest can see. */
static const uint8_t *movie_row(uint32_t at, uint32_t bytes, uint8_t row[4096]) {
    if (!movie_reordered(at)) return (const uint8_t *)SR_HOST(at);
    for (uint32_t i = 0; i < bytes;) {
        const uint32_t run = sr_guest_host_run(at + i, bytes - i);
        memcpy(row + i, SR_HOST(at + i), run);
        i += run;
    }
    return row;
}

static uint32_t movie_note_bytes(const SrMoviePicture *n) {
    const uint32_t bpp = movie_bpp(n->fmt);
    return (n->height - 1u) * n->stride * bpp + n->width * bpp;
}

/* A change detector over the picture's rows, seeded with its stride, format and width: FNV-1a's
 * prime a 64-bit word at a time, each multiply followed by a fold of the high half into the low (so a difference in any bit,
 * bit 63 included, reaches every later step and two differences do not cancel), then the tail bytes.
 * Every byte of every row counts; the bytes between rows (stride past width) do not. It is
 * probabilistic: equal hashes say the bytes are very likely unchanged, never that two pictures are
 * equal (sr_movie_find_copy compares bytes). The height is left out of the seed, so the hash of a
 * picture's first rows, passed as `h`, continues over the rows below them (a picture noted in
 * strips); h 0 starts a new one. */
static uint64_t movie_hash_rows(uint32_t canon, uint32_t stride, uint32_t fmt, uint32_t width,
                                uint32_t height, uint64_t h) {
    const uint64_t prime = 1099511628211ull;
    const uint32_t bpp = movie_bpp(fmt), row = width * bpp, pitch = stride * bpp;
    uint8_t scratch[4096];
    if (!h) {
        h = 1469598103934665603ull;
        h ^= ((uint64_t)stride << 40) | ((uint64_t)fmt << 32) | ((uint64_t)width << 16);
        h *= prime;
    }
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *p = movie_row(canon + y * pitch, row, scratch);
        uint32_t i = 0;
        for (; i + 8u <= row; i += 8u) {
            uint64_t w;
            memcpy(&w, p + i, 8u);
            h ^= w;
            h *= prime;
            h ^= h >> 32;
        }
        for (; i < row; i++) {
            h ^= p[i];
            h *= prime;
        }
    }
    return h ? h : 1u;   /* 0 means "no picture" */
}

/* Whether every pixel of the picture is the pixel at `like`. A picture of more than one colour is
 * told apart within the first row that shows a second one. */
static int movie_one_colour(uint32_t canon, uint32_t stride, uint32_t fmt, uint32_t width,
                            uint32_t height, uint32_t like) {
    const uint32_t bpp = movie_bpp(fmt), row = width * bpp;
    uint8_t scratch[4096], pixel[4], first[4096];
    memcpy(pixel, movie_row(like, bpp, first), bpp);
    for (uint32_t x = 0; x < width; x++) memcpy(first + x * bpp, pixel, bpp);
    for (uint32_t y = 0; y < height; y++)
        if (memcmp(movie_row(canon + y * stride * bpp, row, scratch), first, row) != 0) return 0;
    return 1;
}

/* Whether two pictures share a guest byte. Two spans in one view compare as they are; a reordering
 * view keeps every byte inside its aligned 16 KiB block (offset bits 5 to 9 and 13 move), so against
 * another view the picture is taken as those blocks. */
static int movie_overlaps(const SrMoviePicture *n, uint32_t at, uint32_t bytes) {
    const uint32_t have = movie_note_bytes(n);
    const int moved_n = movie_reordered(n->addr), moved = movie_reordered(at);
    uint64_t lo_n = n->addr, hi_n = lo_n + have, lo = at, hi = lo + bytes;
    if ((moved_n || moved) && ((n->addr ^ at) & ~0x001FFFFFu)) {
        if (moved_n) {
            lo_n = SR_VRAM_CPU_BASE + (n->addr & 0x001FC000u);
            hi_n = SR_VRAM_CPU_BASE + (((uint64_t)(n->addr & 0x001FFFFFu) + have + 0x3FFFu) & ~UINT64_C(0x3FFF));
        }
        if (moved) {
            lo = SR_VRAM_CPU_BASE + (at & 0x001FC000u);
            hi = SR_VRAM_CPU_BASE + (((uint64_t)(at & 0x001FFFFFu) + bytes + 0x3FFFu) & ~UINT64_C(0x3FFF));
        }
    }
    return lo_n < hi && lo < hi_n;
}

static uint64_t s_movie_dropped;   /* notes dropped because every slot was held (stats line) */

void sr_movie_set_tracking(int on) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    s_movie_tracking = on ? 1 : 0;
    if (!on) memset(s_movie_notes, 0, sizeof(s_movie_notes));
}

int sr_movie_tracking(void) { return s_movie_tracking; }
uint64_t sr_movie_dropped(void) { return s_movie_dropped; }

int sr_movie_held(void) {
    if (!s_movie_tracking) return 0;
    for (int i = 0; i < SR_MOVIE_NOTES; i++)
        if (s_movie_notes[i].seq) return 1;
    return 0;
}
uint64_t sr_movie_clock(void) { return s_movie_clock; }

void sr_movie_note_picture(uint32_t owner, uint32_t addr, uint32_t stride, uint32_t fmt,
                           uint32_t width, uint32_t height) {
    sr_movie_note_strip(owner, addr, stride, fmt, width, height, NULL, ace_captions_current(owner));
}

void sr_movie_note_strip(uint32_t owner, uint32_t addr, uint32_t stride, uint32_t fmt,
                         uint32_t width, uint32_t height, const SrMovieRows *rows, uint64_t caption) {
    if (!s_movie_tracking) return;
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    uint32_t canon, bytes;
    if (!movie_span(addr, stride, fmt, width, height, &canon, &bytes)) return;
    SrMoviePicture *slot = NULL;
#ifndef NK_MOVIE_MUTANT_NO_STRIPS   /* the selftest's mutant: every strip is a picture of its own */
    /* The rows right below a held note's, in the decoded picture and in guest memory alike: the
     * note grows by them. Rows of another decoder, other rows, or rows put elsewhere are a new note. */
    for (int i = 0; rows && rows->at && i < SR_MOVIE_NOTES && !slot; i++) {
        SrMoviePicture *n = &s_movie_notes[i];
        uint32_t grown_at, grown;
        if (n->seq && n->owner == owner && n->stride == stride && n->fmt == fmt && n->width == width &&
            n->below == rows->at && n->height + height <= rows->height && n->addr + n->height * stride * movie_bpp(fmt) == canon &&
            movie_span(n->addr, stride, fmt, width, n->height + height, &grown_at, &grown))
            slot = n;
    }
#endif
    if (slot) {
        for (int i = 0; i < SR_MOVIE_NOTES; i++)
            if (s_movie_notes[i].seq && &s_movie_notes[i] != slot && movie_overlaps(&s_movie_notes[i], canon, bytes))
                s_movie_notes[i].seq = 0;
        slot->one_colour = slot->one_colour && movie_one_colour(canon, stride, fmt, width, height, slot->addr);
        slot->hash = movie_hash_rows(canon, stride, fmt, width, height, slot->hash);
        slot->height += height;
        slot->below = rows->below;
        /* The first strip's caption is the picture's. A strip that names another cue leaves none. */
        if (caption && caption != slot->caption) slot->caption = 0;
        slot->seq = ++s_movie_clock;
        return;
    }
    for (int i = 0; i < SR_MOVIE_NOTES; i++) {
        SrMoviePicture *n = &s_movie_notes[i];
        /* A picture written over any byte of an older one replaces it. */
        if (n->seq && movie_overlaps(n, canon, bytes)) n->seq = 0;
        if (!n->seq) { if (!slot || slot->seq) slot = n; }
        else if (!slot || (slot->seq && n->seq < slot->seq)) slot = n;
    }
    if (slot->seq) s_movie_dropped++;   /* every slot held: the oldest note goes */
    slot->addr = canon;
    slot->stride = stride;
    slot->fmt = fmt;
    slot->width = width;
    slot->height = height;
    slot->owner = owner;
    slot->below = rows ? rows->below : 0u;
    slot->one_colour = movie_one_colour(canon, stride, fmt, width, height, canon);
    slot->hash = movie_hash_rows(canon, stride, fmt, width, height, 0u);
    slot->seq = slot->first = ++s_movie_clock;
    slot->caption = caption;
}

void sr_movie_forget_owner(uint32_t owner) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    for (int i = 0; i < SR_MOVIE_NOTES; i++)
        if (s_movie_notes[i].seq && s_movie_notes[i].owner == owner) s_movie_notes[i].seq = 0;
}

int sr_movie_alive(uint64_t seq) {
    if (!seq) return 0;
    for (int i = 0; i < SR_MOVIE_NOTES; i++)
        if (s_movie_notes[i].seq == seq) return 1;
    return 0;
}

/* Whether note `n` still holds the bytes it was noted with. One whose bytes changed is dropped:
 * whatever is there now is not the picture the decoder wrote. */
static int movie_note_unchanged(SrMoviePicture *n) {
    if (movie_hash_rows(n->addr, n->stride, n->fmt, n->width, n->height, 0u) == n->hash) return 1;
    n->seq = 0;
    return 0;
}

int sr_movie_find_pixel(uint32_t addr, uint32_t stride, uint32_t fmt, SrMoviePicture *out,
                        uint32_t *x, uint32_t *y) {
    if (!s_movie_tracking) return 0;
    SrMoviePicture *best = NULL;
    uint32_t bx = 0, by = 0;
    for (int i = 0; i < SR_MOVIE_NOTES; i++) {
        SrMoviePicture *n = &s_movie_notes[i];
        if (!n->seq || n->stride != stride || n->fmt != fmt || addr < n->addr) continue;
        const uint32_t off = addr - n->addr, bpp = movie_bpp(fmt), pitch = stride * bpp;
        if (off >= movie_note_bytes(n) || off % bpp) continue;
        const uint32_t px = (off % pitch) / bpp, py = off / pitch;
        if (px >= n->width || py >= n->height) continue;
        if (best && best->seq > n->seq) continue;
        if (!movie_note_unchanged(n)) continue;
        best = n;
        bx = px;
        by = py;
    }
    if (!best) return 0;
    if (out) *out = *best;
    if (x) *x = bx;
    if (y) *y = by;
    return 1;
}

#ifdef NK_MOVIE_MUTANT_COPY_HASH
/* gpu-coherence-selftest-movie-mutant's second build: the copy is judged by the old word-wise FNV
   fold, in which two differences in bit 63 of two words cancel. The alpha-bit cell must catch it. */
static uint64_t movie_mutant_fold(uint32_t addr, uint32_t stride, uint32_t fmt, uint32_t w, uint32_t h) {
    uint32_t canon, bytes;
    if (!movie_span(addr, stride, fmt, w, h, &canon, &bytes) || !sr_guest_span_readable(canon, bytes)) return 0;
    const uint32_t bpp = movie_bpp(fmt), row = w * bpp, pitch = stride * bpp;
    uint64_t x = 1469598103934665603ull;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *p = (const uint8_t *)SR_HOST(canon + y * pitch);
        for (uint32_t i = 0; i + 8u <= row; i += 8u) {
            uint64_t v;
            memcpy(&v, p + i, 8u);
            x = (x ^ v) * 1099511628211ull;
        }
    }
    return x;
}
#endif

int sr_movie_find_copy(uint32_t addr, uint32_t stride, uint32_t fmt, uint32_t max_w, uint32_t max_h,
                       SrMoviePicture *out) {
    if (!s_movie_tracking) return 0;
    int ambiguous = 0;
    SrMoviePicture *best = NULL;
    for (int i = 0; i < SR_MOVIE_NOTES; i++) {
        SrMoviePicture *n = &s_movie_notes[i];
        if (!n->seq || n->stride != stride || n->fmt != fmt || n->width > max_w || n->height > max_h)
            continue;
#ifndef NK_MOVIE_MUTANT_ONE_COLOUR   /* the selftest's mutant: a black picture is found in any black texture */
        if (n->one_colour) continue;
#endif
        if (best && best->seq > n->seq && !ace_captions_on()) continue;
        uint32_t canon, bytes;
        if (!movie_span(addr, stride, fmt, n->width, n->height, &canon, &bytes) || canon == n->addr) continue;
        /* Both spans are checked (not prepared, as movie_row says), then the rows compared byte for
         * byte: a texture that is not the picture differs within its first bytes, so a rejection
         * costs next to nothing; a copy costs one pass, then one hash of the note. */
#ifdef NK_MOVIE_MUTANT_COPY_HASH
        if (movie_mutant_fold(canon, stride, fmt, n->width, n->height) !=
            movie_mutant_fold(n->addr, stride, fmt, n->width, n->height))
            continue;
#else
        const uint32_t row = n->width * movie_bpp(fmt), pitch = stride * movie_bpp(fmt);
        uint8_t scratch[2][4096];
        uint32_t y = 0;
        while (y < n->height && memcmp(movie_row(canon + y * pitch, row, scratch[0]),
                                       movie_row(n->addr + y * pitch, row, scratch[1]), row) == 0)
            y++;
        if (y != n->height) continue;
#endif
        if (!movie_note_unchanged(n)) continue;
        /* Identical copies with different cues cannot be told apart. */
        if (best && best->caption != n->caption) ambiguous = 1;
        if (!best || best->seq < n->seq) best = n;
    }
    if (!best) return 0;
    if (out) *out = *best;
    if (out && ambiguous) out->caption = 0;
    return 1;
}

/* CPU scanout, including a picture letterboxed inside the framebuffer. */
uint64_t sr_movie_frame_caption(uint32_t addr, uint32_t stride, uint32_t fmt) {
    SrMoviePicture pic;
    if (!ace_captions_on() || !stride || stride > 1024u || fmt > 3u ||
        sr_guest_span_hits_swizzled_vram_mirror(addr, 1u)) return 0;
    const uint32_t lo = sr_vram_cpu_address(addr);
    if (sr_movie_find_pixel(lo, stride, fmt, &pic, NULL, NULL) ||
        sr_movie_find_in(lo, lo + stride * movie_bpp(fmt) * 272u, stride, fmt, 0, &pic) ||
        sr_movie_find_copy(lo, stride, fmt, 480u, 272u, &pic))
        return pic.caption;
    return 0;
}

int sr_movie_find_in(uint32_t lo, uint32_t hi, uint32_t stride, uint32_t fmt, uint64_t after,
                     SrMoviePicture *out) {
    if (!s_movie_tracking) return 0;
    SrMoviePicture *best = NULL;
    for (int i = 0; i < SR_MOVIE_NOTES; i++) {
        SrMoviePicture *n = &s_movie_notes[i];
        /* From its first strip on, `after` excepted: a GE write between two strips is over the first.
         * A picture behind a reordering view has another address, so it is never in [lo, hi). */
        if (!n->seq || n->first <= after || n->stride != stride || n->fmt != fmt) continue;
        if (n->addr < lo || (uint64_t)n->addr + movie_note_bytes(n) > hi) continue;
        if (best && best->seq > n->seq) continue;
        if (!movie_note_unchanged(n)) continue;
        best = n;
    }
    if (!best) return 0;
    if (out) *out = *best;
    return 1;
}

/* Decode a GE 24-bit float mantissa word to IEEE-754 float.
 * The GE stores floats as the upper 24 bits of a 32-bit float (mantissa only; exp+sign). */
static float decode_float24(uint32_t data) {
    uint32_t f = data << 8;
    float r; memcpy(&r, &f, 4); return r;
}
/* The 24-bit word decode_float24 read. */
static uint32_t encode_float24(float value) {
    uint32_t f; memcpy(&f, &value, 4); return f >> 8;
}

/* The drawing region's end (REGION2) bounds what is drawn as the scissor's does: cell rg-end of
 * PSP-GE-FAMILY-001 (#5717, PSP-3000). ge.scis_x2 and scis_y2 hold the nearer of the two ends, so
 * both renderers stop there; the ends as the list wrote them are kept here. Until a list writes
 * REGION2 only the scissor bounds. REGION1 also moves the destination (region_move). */
#define GE_REGION_END_NONE 0xFFFFFu
static uint32_t s_scissor_end, s_region_end = GE_REGION_END_NONE;

static void ge_bound_drawing(uint32_t scissor_end, uint32_t region_end) {
    s_scissor_end = scissor_end;
    s_region_end = region_end;
    const uint32_t sx = scissor_end & 0x3FFu, sy = (scissor_end >> 10) & 0x3FFu;
    const uint32_t rx = region_end & 0x3FFu, ry = (region_end >> 10) & 0x3FFu;
    ge.scis_x2 = (int)(sx < rx ? sx : rx);
    ge.scis_y2 = (int)(sy < ry ? sy : ry);
}

static void ge_state_init(void) {
    s_ge_state_serial++;
    memset(s_ge_command, 0, sizeof(s_ge_command));
    memset(s_ge_proj_readback, 0, sizeof(s_ge_proj_readback));
    ge.region_start = 0;
    ge_bound_drawing((271u << 10) | 479u, GE_REGION_END_NONE);
    ge.maxz = 0xFFFF;
    ge.tex_scale_u = ge.tex_scale_v = 1.0f;
    ge.shade_gouraud = 1;
    ge.amb_alpha = 0xFF;   /* lit alpha multiplies by this; 0 would blank lit geometry pre-init */
    ge.morph_weight[0] = 1.0f;
    ge.last_normal[2] = 1.0f;
    s_ge_inited = 1;
}

uint32_t ge_get_cmd(uint32_t cmd) {
    if (cmd > 0xffu) return 0u;
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    if (!s_ge_inited) ge_state_init();
    return s_ge_command[cmd];
}

uint32_t ge_get_matrix(uint32_t type, uint32_t words[16]) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    if (!s_ge_inited) ge_state_init();
    if (type == GE_MTX_PROJECTION) {
        memcpy(words, s_ge_proj_readback, sizeof(s_ge_proj_readback));
        return 16u;
    }
    const float *m;
    if (type < GE_MTX_WORLD) m = ge.bone + 12u * type;
    else if (type == GE_MTX_WORLD) m = ge.world;
    else if (type == GE_MTX_VIEW) m = ge.view;
    else if (type == GE_MTX_TEXGEN) m = ge.tgen;
    else return 0u;
    for (uint32_t i = 0; i < 12u; i++) words[i] = encode_float24(m[i]);
    return 12u;
}

/* Test-only (hle_thread_selftest): deliberately wrong raster rules, so the PSP cells are shown
 * to catch each of them (#343, #2193). 0 is the measured rule set. */
enum {
    GE_RASTER_MUTANT_NONE = 0,
    GE_RASTER_MUTANT_FILL_BOTTOM_RIGHT = 1, /* keep E == 0 pixels on bottom and right edges */
    GE_RASTER_MUTANT_SNAP_HALF = 2,         /* round corners to the nearest sixteenth, not down */
    GE_RASTER_MUTANT_DITHER_SHIFTED = 3,    /* read the dither matrix at (x + 1, y + 1) */
    GE_RASTER_MUTANT_DEPTH_STOPS_AT_ZBW = 4, /* refuse depth writes at columns at or past zbw */
    GE_RASTER_MUTANT_THROUGH_NAN_ZERO = 5,  /* a through-mode z of NaN 0x7fc00000 stores 0 */
};
static int s_raster_mutant;
void ge_test_set_raster_mutant(int mutant) { s_raster_mutant = mutant; }

/* ---- Depth buffer ----
 * Software 16-bit depth buffer, one entry per pixel, max stride 512.
 * Only active when ge.ztest_enable is set. */
static uint16_t s_zbuf[272 * 512];
static uint32_t s_zbuf_guest_base;
static uint32_t s_zbuf_guest_stride;
static uint32_t s_zbuf_guest_rows;      /* ge_zbuf_rows of the two above, set where the span below is */
/* The installed surface's guest span, [first, end): ge_zbuf_guest_span_bounds of the base,
 * stride and layout, stored by each path that sets s_zbuf_guest_valid and read only while it is set.
 * Every colour pixel the rasteriser loads or stores and every CPU access to VRAM asks whether it
 * overlaps this span, so it is read here and not worked out again: that cut the software GE's
 * time per frame on a New 3DS by a fifth (#3492). */
static uint32_t s_zbuf_guest_first, s_zbuf_guest_end;
static int s_zbuf_guest_valid;
static int s_zbuf_guest_dirty;
/* The saved flag was 1 for any valid surface when all used the 16-bit picture layout. */
static int s_zbuf_guest_16bit;
/* Last refused base and stride for each layout. A zero stride means none. */
static uint32_t s_zbuf_refused_base[2], s_zbuf_refused_stride[2];
static int s_zbuf_boundary_reported;

static uint32_t zbuf_stride(void) { return ge.zbw ? ge.zbw : (ge.fbw ? ge.fbw : 512); }

/* In an aligned power-of-two block the low bits vary freely. Permute their mask too:
 * the lowest and highest images have all those bits clear and set, respectively. */
static void ge_zbuf_range_extremes(uint64_t lo, uint64_t hi, int depth_8888,
                                   uint64_t *min_out, uint64_t *max_out) {
    uint64_t mn = UINT64_MAX, mx = 0u;
    uint64_t v = lo;
    while (v <= hi) {
        unsigned k = 0u;
        while (k < 40u && (v & ((1ull << (k + 1u)) - 1u)) == 0u &&
               v + ((1ull << (k + 1u)) - 1u) <= hi)
            k++;
        uint64_t low_mask = (1ull << k) - 1u;
        uint32_t image = ge_zbuf_guest_address((uint32_t)v, depth_8888);
        uint32_t varying = ge_zbuf_permute((uint32_t)low_mask, depth_8888);
        uint32_t block_lo = image & ~varying;
        uint32_t block_hi = image | varying;
        if (block_lo < mn) mn = block_lo;
        if (block_hi > mx) mx = block_hi;
        v += low_mask + 1u;
    }
    *min_out = mn;
    *max_out = mx;
}

/* The rows of a depth buffer: 272, or, for a base too near the end of VRAM for them, the whole rows
 * that lie inside VRAM (0 when not one does, or when the base is outside the linear 0x040 view).
 * The GE has no buffer height, and a title may keep the buffer of a short picture there: a PSP-3000
 * draws with a 256-wide one at offset 0x1E0000, whose 256 rows end with VRAM (#5670). What it does
 * in the rows past the end is unmeasured; zbuf_past_block_address drops their words by name. */
uint32_t ge_zbuf_rows(uint32_t base, uint32_t stride) {
    const uint32_t end = SR_VRAM_CPU_BASE + 0x00200000u;
    if (stride == 0u || base < SR_VRAM_CPU_BASE || base >= end) return 0u;
    const uint32_t fit = (end - base) / 2u / stride;
    return fit < 272u ? fit : 272u;
}

/* The span covers the physical addresses of the surface's words. Computing it
 * walks the range's blocks each time, so whoever asks on every VRAM access keeps the answer:
 * s_zbuf_guest_first and s_zbuf_guest_end here, DepthEnt in ge_gpu.c (#1296, #4664). */
int ge_zbuf_guest_span_bounds(uint32_t base, uint32_t stride, int depth_8888,
                              uint32_t *first, uint32_t *end) {
    if (stride == 0u || stride > 512u || !first || !end) return 0;
    uint32_t pixels = stride * ge_zbuf_rows(base, stride);
    if (pixels == 0u) return 0;
    uint64_t lo = base;
    uint64_t hi = (uint64_t)base + 2u * ((uint64_t)pixels - 1u);
    uint64_t min_addr, max_addr;
    ge_zbuf_range_extremes(lo, hi, depth_8888, &min_addr, &max_addr);
    /* Past the last word: max_addr is that word's address or its odd byte's. Exact, as a surface
     * may end where VRAM does (#5670). */
    uint64_t end64 = (max_addr | 1u) + 1u;
    if (min_addr > UINT32_MAX || end64 > UINT32_MAX) return 0;
    *first = (uint32_t)min_addr;
    *end = (uint32_t)end64;
    return *first < *end;
}

static void ge_zbuf_boundary(const char *code, const char *sentence) {
    if (s_zbuf_boundary_reported) return;
    s_zbuf_boundary_reported = 1;
    fprintf(stderr, "SEMANTIC_BOUNDARY: %s; %s\n", code, sentence);
}

/* On success *first and *end hold the surface's span, for the caller that installs it. */
static int ge_zbuf_layout_valid(uint32_t base, uint32_t stride, int depth_8888,
                                uint32_t *first, uint32_t *end) {
    if (stride == 0u || stride > 512u) {
        ge_zbuf_boundary("VRAM_DEPTH_STRIDE_UNSUPPORTED",
                         "depth strides above 512 pixels are not supported yet.");
        return 0;
    }
    if ((base & 0x40u) != 0u) {
        ge_zbuf_boundary("VRAM_DEPTH_BIT6_UNRESOLVED",
                         "depth buffers with bit 6 set are not supported yet: the PSP wrote no depth for zbp 0x0cc040 (2026-10-21), so that placement is unresolved.");
        return 0;
    }
    /* The surface's rows (ge_zbuf_rows) lie in the 2 MiB of physical VRAM through the linear 0x040
     * view: its accessors copy through SR_HOST_LINEAR, which does not translate the 0x042-0x046
     * mirrors, so a span past 0x04200000 or based in a mirror would miss VRAM. */
    if (!ge_zbuf_guest_span_bounds(base, stride, depth_8888, first, end) ||
        *first < SR_VRAM_CPU_BASE || *end > SR_VRAM_CPU_BASE + 0x00200000u) {
        ge_zbuf_boundary("VRAM_DEPTH_SPAN_UNSUPPORTED",
                         "depth buffers without one whole row in VRAM's 0x04000000 view are not supported yet: draws that use depth are dropped.");
        return 0;
    }
    return 1;
}

/* Copy up to the next address bit that changes place, even for a partial first run. */
static int ge_zbuf_copy_row(uint32_t y, uint32_t base, uint32_t stride, int depth_8888, int to_guest) {
    const uint32_t block = depth_8888 ? 32u : 64u;
    uint16_t *row = s_zbuf + y * stride;
    for (uint32_t x = 0, run; x < stride; x += run) {
        const uint32_t addr = ge_zbuf_guest_address(base + (y * stride + x) * 2u, depth_8888);
        run = (block + 1u - (addr & (block - 1u))) / 2u;
        if (run > stride - x) run = stride - x;
        if (!sr_inrange_n(addr, run * 2u)) return 0;
        if (to_guest) memcpy(SR_HOST_LINEAR(addr), row + x, run * 2u);
        else memcpy(row + x, SR_HOST_LINEAR(addr), run * 2u);
    }
    return 1;
}

static int ge_zbuf_range_overlaps(uint32_t addr, uint32_t width) {
    if (!s_zbuf_guest_valid || width == 0u) return 0;
    const uint64_t access_end = (uint64_t)addr + width;
    return addr < s_zbuf_guest_end && s_zbuf_guest_first < access_end;
}

int ge_zbuf_materialize_current(void) {
    if (!s_zbuf_guest_valid || !s_zbuf_guest_dirty) return 1;
    for (uint32_t y = 0; y < s_zbuf_guest_rows; y++)
        if (!ge_zbuf_copy_row(y, s_zbuf_guest_base, s_zbuf_guest_stride, !s_zbuf_guest_16bit, 1)) return 0;
    s_zbuf_guest_dirty = 0;
    if (s_gpu && s_gpu->depth_written)
        s_gpu->depth_written(s_zbuf_guest_base, s_zbuf_guest_stride, !s_zbuf_guest_16bit,
                             s_zbuf_guest_first, s_zbuf_guest_end - s_zbuf_guest_first);
    return 1;
}

int ge_zbuf_prepare_current(void) {
    uint32_t base = ge.zbp ? SR_PHYS(ge.zbp) : SR_VRAM_CPU_BASE;
    if (base < 0x00200000u) base += SR_VRAM_CPU_BASE;
    uint32_t stride = zbuf_stride();
    const int depth_8888 = ge.fbfmt == 3u;
    if (s_zbuf_guest_valid && s_zbuf_guest_base == base && s_zbuf_guest_stride == stride &&
        s_zbuf_guest_16bit == !depth_8888) return 1;
    if (s_zbuf_refused_stride[depth_8888] == stride && s_zbuf_refused_base[depth_8888] == base) return 0;
    uint32_t first, end;
    if (!ge_zbuf_layout_valid(base, stride, depth_8888, &first, &end)) {
        s_zbuf_refused_base[depth_8888] = base;
        s_zbuf_refused_stride[depth_8888] = stride;
        return 0;
    }
    const uint32_t rows = ge_zbuf_rows(base, stride);

    if (!ge_zbuf_materialize_current()) {
        ge_zbuf_boundary("VRAM_DEPTH_WRITEBACK_FAILED",
                         "the previous depth surface could not be written to guest VRAM yet.");
        return 0;
    }
    for (uint32_t y = 0; y < rows; y++) {
        uint32_t row = y * stride;
        if (!ge_zbuf_copy_row(y, base, stride, depth_8888, 0)) return 0;
        if (stride < 512u)
            memset(s_zbuf + row + stride, 0,
                   (size_t)(512u - stride) * sizeof s_zbuf[0]);
    }
    if (rows < 272u)
        memset(s_zbuf + rows * stride, 0, sizeof s_zbuf - (size_t)rows * stride * sizeof s_zbuf[0]);
    s_zbuf_guest_base = base;
    s_zbuf_guest_stride = stride;
    s_zbuf_guest_16bit = !depth_8888;
    s_zbuf_guest_dirty = 0;
    s_zbuf_guest_rows = rows;
    s_zbuf_guest_first = first;
    s_zbuf_guest_end = end;
    s_zbuf_guest_valid = 1;
    return 1;
}

static void ge_zbuf_note_write(void) {
    if (!s_zbuf_guest_valid) return;
    s_zbuf_guest_dirty = 1;
    ge_set_vram_read_pending(1);
}

void ge_zbuf_note_external_write(void) {
    uint32_t base = ge.zbp ? SR_PHYS(ge.zbp) : SR_VRAM_CPU_BASE;
    if (base < 0x00200000u) base += SR_VRAM_CPU_BASE;
    uint32_t stride = zbuf_stride();
    uint32_t first, end;
    if (!ge_zbuf_layout_valid(base, stride, ge.fbfmt == 3u, &first, &end)) return;
    s_zbuf_guest_16bit = ge.fbfmt != 3u;
    s_zbuf_guest_base = base;
    s_zbuf_guest_stride = stride;
    s_zbuf_guest_rows = ge_zbuf_rows(base, stride);
    s_zbuf_guest_first = first;
    s_zbuf_guest_end = end;
    s_zbuf_guest_valid = 1;
    ge_zbuf_note_write();
}

void ge_zbuf_invalidate_guest_span(uint32_t addr, uint32_t bytes) {
    if (!s_zbuf_guest_valid ||
        !ge_zbuf_range_overlaps(SR_PHYS(addr), bytes)) return;
    s_zbuf_guest_valid = 0;
    s_zbuf_guest_dirty = 0;
}

static void ge_vram_coherence_failure(const char *code, const char *sentence) {
    fprintf(stderr, "SEMANTIC_BOUNDARY: %s; %s\n", code, sentence);
    fflush(stderr);
    /* The process ends on the thread that runs the guest, whose state the exit handlers read. */
    if (s_ge_thread_current && s_ge_thread_fatal) s_ge_thread_fatal();
    exit(EXIT_FAILURE);
}

static void ge_ram_target_failure(void) {
    ge_vram_coherence_failure("RAM_RENDERER_READBACK_FAILED",
                              "a picture the renderer drew into main RAM could not be written back yet.");
}

static void ge_ram_target_prepare(uint32_t addr, uint32_t bytes) {
    if (s_gpu && s_gpu->ram_prepare && !s_gpu->ram_prepare(addr, bytes)) ge_ram_target_failure();
}

/* Every colour target in main RAM back to guest memory, and given up (GeGpuHooks.ram_release). */
static void ge_ram_target_release(void) {
    if (g_ge_ram_hi && s_gpu && s_gpu->ram_release && !s_gpu->ram_release()) ge_ram_target_failure();
}

static int ge_vram_pending_now(void) {
    return s_zbuf_guest_dirty || (s_gpu && s_gpu->vram_pending && s_gpu->vram_pending());
}

void ge_thread_set_busy(int busy) {
    g_ge_thread_busy = busy;
    ge_set_vram_read_pending(busy ? 1 : ge_vram_pending_now());
}

void sr_ge_vram_read_prepare(uint32_t physical_addr, uint32_t width) {
    ge_thread_gate(GE_THREAD_WAIT_VRAM_READ);
    if (s_zbuf_guest_dirty && ge_zbuf_range_overlaps(physical_addr, width) &&
        !ge_zbuf_materialize_current())
        ge_vram_coherence_failure("VRAM_DEPTH_WRITEBACK_FAILED",
                                  "the GE depth surface could not be materialized for a CPU read yet.");
    if (s_gpu && s_gpu->vram_read && !s_gpu->vram_read(physical_addr, width))
        ge_vram_coherence_failure("VRAM_RENDERER_READBACK_FAILED",
                                  "renderer-owned VRAM could not be materialized for a CPU read yet.");

    ge_set_vram_read_pending(ge_vram_pending_now());
}

void sr_ge_vram_write_prepare(uint32_t physical_addr, uint32_t width) {
    ge_thread_gate(GE_THREAD_WAIT_VRAM_WRITE);
    uint32_t canonical = sr_vram_cpu_aperture(physical_addr)
                       ? sr_vram_cpu_address(physical_addr) : SR_PHYS(physical_addr);
    if (ge_zbuf_range_overlaps(canonical, width)) {
        if (!ge_zbuf_materialize_current())
            ge_vram_coherence_failure("VRAM_DEPTH_WRITEBACK_FAILED",
                                      "the GE depth surface could not be preserved before a CPU store yet.");
        /* Bulk stores can finish with just sr_gpu_vram_dirty. Reload their bytes
         * before another depth draw can write the whole surface back. */
        s_zbuf_guest_valid = 0;
    }
    if (s_gpu && s_gpu->vram_write_prepare &&
        !s_gpu->vram_write_prepare(canonical, width))
        ge_vram_coherence_failure("VRAM_DEPTH_WRITEBACK_FAILED",
                                  "the Vulkan depth surface could not be preserved before a CPU store yet.");
}

/* Once the host shows a GPU-resident scanout, a later CPU store or GE draw can
 * change that image without another SetFrameBuf. Keep this signal independent of
 * the renderer's pending ranges, which it can consume before VBLANK. */
static struct {
    uint32_t first, end, pitch, visible_row;
    int written;
} s_scanout_cpu_watch;

void ge_watch_cpu_scanout(uint32_t first, uint32_t end, uint32_t pitch, uint32_t visible_row) {
    s_scanout_cpu_watch.first = first;
    s_scanout_cpu_watch.end = end;
    s_scanout_cpu_watch.pitch = pitch;
    s_scanout_cpu_watch.visible_row = visible_row;
    s_scanout_cpu_watch.written = 0;
}

int ge_scanout_written(void) {
    return s_scanout_cpu_watch.written;
}

static void ge_note_scanout_cpu_write(uint32_t addr, uint32_t bytes) {
    if (!bytes || addr >= s_scanout_cpu_watch.end ||
        (uint64_t)addr + bytes <= s_scanout_cpu_watch.first)
        return;
    /* Narrow strides overlap rows. With a wider stride, only a write that
     * starts in a visible row or crosses the padding into one can wake it. */
    if (addr < s_scanout_cpu_watch.first ||
        s_scanout_cpu_watch.pitch <= s_scanout_cpu_watch.visible_row) {
        s_scanout_cpu_watch.written = 1;
        return;
    }
    const uint32_t row_offset = (addr - s_scanout_cpu_watch.first) % s_scanout_cpu_watch.pitch;
    if (row_offset < s_scanout_cpu_watch.visible_row ||
        bytes > s_scanout_cpu_watch.pitch - row_offset)
        s_scanout_cpu_watch.written = 1;
}

/* A draw whose target starts inside the shown picture changes it too: a program that keeps one
 * buffer never calls SetFrameBuf again (SDL 1.2's software surface, #5709). */
static void ge_note_scanout_draw(void) {
    ge_note_scanout_cpu_write(SR_PHYS(ge.fbp), 1u);
}

static void ge_watch_store(uint32_t canonical, uint32_t width) {
    if (s_scanout_cpu_watch.first && !s_scanout_cpu_watch.written && !s_ge_capture_own_store)
        ge_note_scanout_cpu_write(canonical, width);
}

int sr_ge_vram_store_word(uint32_t addr, uint32_t value) {
    /* Check ownership before reading any state the GE thread can change. */
    if (g_ge_thread_busy || g_ge_capture_active || s_texcache_vram) return 0;
    const uint32_t canonical = sr_vram_cpu_address(addr);
    if (ge_zbuf_range_overlaps(canonical, 4u)) return 0;
    if (s_gpu && (!s_gpu->vram_word_direct || !s_gpu->vram_word_direct(canonical))) return 0;
    memcpy(SR_HOST_LINEAR(canonical), &value, sizeof value);
    ge_watch_store(canonical, 4u);
    return 1;
}

void sr_ge_vram_write_commit(uint32_t physical_addr, uint32_t width) {
    ge_thread_gate(GE_THREAD_WAIT_VRAM_WRITE);
    uint32_t canonical = sr_vram_cpu_aperture(physical_addr)
                       ? sr_vram_cpu_address(physical_addr) : SR_PHYS(physical_addr);
    if (s_zbuf_guest_valid && ge_zbuf_range_overlaps(canonical, width)) {
        s_zbuf_guest_valid = 0;
        s_zbuf_guest_dirty = 0;
    }
    if (g_ge_capture_active && !s_ge_capture_own_store)
        ge_capture_note_cpu_vram_store(physical_addr, width);
    ge_watch_store(canonical, width);
    sr_gpu_vram_dirty(physical_addr, width);
    ge_set_vram_read_pending(ge_vram_pending_now());
}

uint16_t *ge_zbuf_ptr(void) {
    return ge_zbuf_prepare_current() ? s_zbuf : NULL;
}
uint32_t  ge_zbuf_stride(void) { return zbuf_stride(); }

void ge_replay_restore(const GeState *state, const uint16_t *zbuf) {
    if (!state || !zbuf) return;
    ge = *state;
    for (int i = 0; i < 16; i++) s_ge_proj_readback[i] = encode_float24(ge.proj[i]);
    s_ge_command[GE_REGION1] = ge.region_start;
    /* A capture holds the bound that was in force, not which of the two set it: a list of the
     * replay that sends a wider scissor draws past a region end the live run had. */
    ge_bound_drawing(((uint32_t)state->scis_y2 << 10) | (uint32_t)state->scis_x2, GE_REGION_END_NONE);
    s_ge_state_serial++;
    memcpy(s_zbuf, zbuf, sizeof(s_zbuf));
    s_zbuf_guest_base = state->zbp ? SR_PHYS(state->zbp) : SR_VRAM_CPU_BASE;
    if (s_zbuf_guest_base < 0x00200000u) s_zbuf_guest_base += SR_VRAM_CPU_BASE;
    s_zbuf_guest_stride = state->zbw ? state->zbw : (state->fbw ? state->fbw : 512u);
    /* The captured VRAM already holds the live depth: capture begin materializes a dirty
     * surface into VRAM before copying it. The captured blob need not be valid or belong to
     * this zbp and zbw, so the first depth access reloads from the captured VRAM, as the
     * live run would, instead of trusting the blob. */
    s_zbuf_guest_valid = 0;
    s_zbuf_guest_dirty = 0;
    if (s_tr_enabled > 0) ge_transition_trace_sync_written();
    s_ge_inited = 1;
    s_sp = 0;
    s_sig_sp = 0;
    s_hw_floor = 0;
    s_stalled_signal = 0;
    s_stalled_signal_op = 0;
    s_bbox_visible = 1;
    g_ge_stall_addr = 0;
}

static inline int raster_columns(void);

/* Depth pixel (x, y) is word y * zbw + x of the depth buffer for every column, at or past zbw
 * too: the write and the test both use that index, so a column past zbw is the next row's word
 * and, on the last rows, a word past the buffer's 272 rows (PSP-GE-RASTER-004, PSP-3000,
 * 2026-11-20, docs/HARDWARE_ORACLE.md: at zbw 256 a tested draw and a clear-mode depth-only
 * sprite both wrote a column past zbw into the next row, and a 512x272 depth-only clear wrote
 * 0x11100 words, 256 x 272 + 256). Only zbw 256 and 512 were measured; the index is the one
 * ztest_compare_px always read.
 *
 * s_zbuf holds the rows (ge_zbuf_rows: 272, or fewer near the end of VRAM) that
 * ge_zbuf_prepare_current loads and ge_zbuf_materialize_current writes back, at the buffer's
 * stride. A word at or past rows * zbw is outside that copy: it is
 * read and written in guest VRAM, at the address the same rule gives (ge_zbuf_guest_address),
 * through the guest accessors so the coherence hooks and the GE capture see it as they see a
 * colour pixel. Every index formed is in range of s_zbuf: zbuf_write_px and ztest_compare_px
 * take x below 1024 (region_move; else below 512, raster_columns) and y below 272 at a stride of at
 * most 512 (ge_zbuf_layout_valid refuses a wider one), so y * zbw + x is at most 271 * 512 + 1023, and
 * s_zbuf itself is indexed only below rows * zbw. */
static int zbuf_past_block_address(uint32_t idx, uint32_t *addr) {
    static int reported;
    if (idx < 273u * 512u) {
        /* s_zbuf_guest_base lies in VRAM and 2 * idx is below 0x44400: no overflow. */
        const uint32_t a = ge_zbuf_guest_address(s_zbuf_guest_base + 2u * idx, !s_zbuf_guest_16bit);
        if (a >= SR_VRAM_CPU_BASE && a <= SR_VRAM_CPU_BASE + 0x00200000u - 2u) {
            *addr = a;
            return 1;
        }
    }
    if (!reported) {
        reported = 1;
        fprintf(stderr, "SEMANTIC_BOUNDARY: VRAM_DEPTH_PAST_VRAM; a depth word past the depth "
                        "buffer's last row would lie past the end of VRAM, where the PSP's address "
                        "for it is unmeasured: it is neither written nor read.\n");
    }
    return 0;
}

static __attribute__((noinline)) void zbuf_past_block_store(uint32_t idx, uint16_t z) {
    uint32_t addr;
    if (zbuf_past_block_address(idx, &addr)) MEM_W16(addr, z);
}

static __attribute__((noinline)) int zbuf_past_block_load(uint32_t idx, uint16_t *z) {
    uint32_t addr;
    if (!zbuf_past_block_address(idx, &addr)) return 0;
    *z = MEM_R16(addr);
    return 1;
}

/* A depth write of pixel (x, y) to the current surface (prepared by the caller). */
static inline void zbuf_write_px(int x, int y, uint16_t z) {
    const uint32_t stride = zbuf_stride();
    const uint32_t cols = s_raster_mutant == GE_RASTER_MUTANT_DEPTH_STOPS_AT_ZBW ? stride : 1024u;
    if ((uint32_t)x >= cols || (uint32_t)y >= 272u || stride > 512u) return;
    const uint32_t idx = (uint32_t)y * stride + (uint32_t)x;
    if (__builtin_expect(idx < s_zbuf_guest_rows * stride, 1)) {
        s_zbuf[idx] = z;
        ge_zbuf_note_write();
    } else {
        zbuf_past_block_store(idx, z);
        /* The guest store wrote a dirty surface back first and, when the word lies inside the
         * surface's span, dropped the cached copy (sr_ge_vram_write_commit): reload it so the
         * primitive's later writes land in a valid copy. */
        (void)ge_zbuf_prepare_current();
    }
}

static void zbuf_fill_rect(int x0, int y0, int x1, int y1, uint16_t z) {
    if (__builtin_expect(s_wing != NULL, 0)) {
        /* A wing canvas: its own depth, clipped to the pass's columns and the scissor rows,
         * as a GPU backend's scissor clips the same clear. */
        if (x0 < s_wing_x0) x0 = s_wing_x0;
        if (x1 > s_wing_x1) x1 = s_wing_x1;
        if (y0 < ge.scis_y1) y0 = ge.scis_y1;
        if (y1 > ge.scis_y2) y1 = ge.scis_y2;
        if (y0 < 0) y0 = 0;
        if (y1 > 271) y1 = 271;
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) s_wing->depth[WING_PX(x, y)] = z;
        return;
    }
    if (!ge_zbuf_prepare_current()) return;
    /* The pixels the clear's colour reaches: the scissor (PSP-GE-RASTER-004 dc-scissor), inside
     * the target's columns and 272 rows, as fill_rect_clear_fast and a GPU backend's scissor clip
     * it. Each is word y * zbw + x (zbuf_write_px), a column past zbw included. */
    const uint32_t stride = zbuf_stride();
    if (stride > 512u) return;
    int last_col = raster_columns() - 1;
    if (s_raster_mutant == GE_RASTER_MUTANT_DEPTH_STOPS_AT_ZBW && (int)stride - 1 < last_col)
        last_col = (int)stride - 1;
    if ((int)ge.scis_x2 < last_col) last_col = (int)ge.scis_x2;
    const int last_row = (int)ge.scis_y2 < 271 ? (int)ge.scis_y2 : 271;
    if (x0 < (int)ge.scis_x1) x0 = (int)ge.scis_x1;
    if (y0 < (int)ge.scis_y1) y0 = (int)ge.scis_y1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > last_col) x1 = last_col;
    if (y1 > last_row) y1 = last_row;
    if (x0 > x1 || y0 > y1) return;
    /* Row y covers words y * zbw + x0 to y * zbw + x1, at most 271 * 512 + 511; the part below
     * rows * zbw is in s_zbuf. Rows overlap when the rectangle is wider than zbw; every word
     * gets the same z, so the order does not matter. */
    const uint32_t block = s_zbuf_guest_rows * stride;
    for (int y = y0; y <= y1; y++) {
        const uint32_t first = (uint32_t)y * stride + (uint32_t)x0;
        const uint32_t end = (uint32_t)y * stride + (uint32_t)x1 + 1u;
        for (uint32_t i = first; i < (end < block ? end : block); i++) s_zbuf[i] = z;
    }
    ge_zbuf_note_write();
    /* The words past the buffer's last row, last: the first guest store writes the surface
     * back and may drop the cached copy, which nothing here reads again. */
    if ((uint32_t)y1 * stride + (uint32_t)x1 < block) return;
    for (int y = y0; y <= y1; y++) {
        const uint32_t first = (uint32_t)y * stride + (uint32_t)x0;
        const uint32_t end = (uint32_t)y * stride + (uint32_t)x1 + 1u;
        for (uint32_t i = first > block ? first : block; i < end; i++) zbuf_past_block_store(i, z);
    }
}

static void stat_zfail(void);
static int ztest_compare_px(int x, int y, uint16_t z) {
    uint16_t cur;
    if (__builtin_expect(s_wing != NULL, 0)) {
        cur = s_wing->depth[WING_PX(x, y)];
    } else {
        if (!ge_zbuf_prepare_current()) return 0;
        /* The word zbuf_write_px writes for (x, y), a column past zbw included. */
        const uint32_t stride = zbuf_stride();
        const uint32_t idx = (uint32_t)(y * (int)stride + x);
        if (__builtin_expect(idx < s_zbuf_guest_rows * stride, 1)) cur = s_zbuf[idx];
        else if (!zbuf_past_block_load(idx, &cur)) return 0;
    }
    int pass;
    switch (ge.ztest & 7) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = (z == cur); break;
        case 3: pass = (z != cur); break;
        case 4: pass = (z < cur); break;
        case 5: pass = (z <= cur); break;
        case 6: pass = (z > cur); break;
        case 7: pass = (z >= cur); break;
        default: pass = 1;
    }
    if (!pass) stat_zfail();
    return pass;
}

/* Clamp interpolated depth to the 16-bit range. minz/maxz are NOT a clamp: the PSP
 * depth-range test DISCARDS transform-mode pixels outside [minz,maxz] (see zrange_ok). */
static uint16_t clamp_z(float zf) {
    if (zf < 0.0f) zf = 0.0f; else if (zf > 65535.0f) zf = 65535.0f;
    return (uint16_t)zf;
}

/* PSP depth-range test (PPSSPP DrawPixel.cpp DrawSinglePixel): every transform-mode pixel
 * with z outside [minz,maxz] is dropped — even in clear mode, even with z-test disabled.
 * Games use this to mask effect passes (e.g. the hangar reflection copy of the aircraft).
 * Clamping instead of discarding made those passes paint over the scene. */
static int zrange_ok(float zf, int persp) {
    if (!persp) return 1;
    int z = (int)zf;
    return z >= (int)ge.minz && z <= (int)ge.maxz;
}

/* Decode the vertex format. Supports 8/16/float texcoord, colour, normal, and position.
 * Returns the stride; fills offsets (-1 if absent). through=1 means screen-space (2D). */
typedef struct {
    int stride, one_stride, morph_n, tc_off, tc_fmt, col_off, col_fmt;
    int nrm_off, nrm_fmt;    /* normal (lighting; -1 if absent) */
    int pos_off, pos_fmt;
    int w_off, w_fmt, w_n;   /* skinning weights (w_n==0 if absent) */
    int through;
} VFmt;

static void decode_vtype(uint32_t vt, VFmt *v) {
    memset(v, 0, sizeof(*v));
    v->nrm_off = -1; v->tc_off = -1; v->col_off = -1;
    int tc = vt & 3, col = (vt >> 2) & 7, nrm = (vt >> 5) & 3, pos = (vt >> 7) & 3;
    int wt = (vt >> 9) & 3;   /* weight format (skinning) */
    int wc = (vt >> 14) & 7;  /* weight count */
    v->morph_n = (int)((vt >> 18) & 7) + 1;
    v->through = (vt >> 23) & 1;

    static const int csz[4] = { 0, 1, 2, 4 };               /* none/8-bit/16-bit/float */
    static const int colsz[8] = { 0, 0, 0, 0, 2, 2, 2, 4 }; /* 4=5650,5=5551,6=4444,7=8888 */
    int off = 0, maxa = 1;

    /* Skinning weights come first in the vertex if present. The count field is n-1: wc==0
     * with a nonzero format means ONE weight (the old `wt && wc` guard skipped that case,
     * misaligning every later field — the hangar aircraft uses single-weight vertices). */
    if (wt) {
        int a = csz[wt];
        off = (off + a - 1) & ~(a - 1);
        v->w_fmt = wt; v->w_n = wc + 1; v->w_off = off;
        off += a * (wc + 1);
        if (a > maxa) maxa = a;
    }

    v->tc_fmt = tc;
    if (tc) { int a = csz[tc]; off = (off+a-1)&~(a-1); v->tc_off = off; off += a*2; if (a>maxa) maxa=a; }

    v->col_fmt = col;
    if (col) { int a = colsz[col]; off = (off+a-1)&~(a-1); v->col_off = off; off += a; if (a>maxa) maxa=a; }

    v->nrm_fmt = nrm;
    if (nrm) { int a = csz[nrm]; off = (off+a-1)&~(a-1); v->nrm_off = off; off += a*3; if (a>maxa) maxa=a; }

    v->pos_fmt = pos;
    { int a = csz[pos ? pos : 3]; off = (off+a-1)&~(a-1); v->pos_off = off; off += a*3; if (a>maxa) maxa=a; }

    v->one_stride = (off + maxa - 1) & ~(maxa - 1);
    v->stride = v->one_stride * v->morph_n;
}

/* Host bytes of a guest span wholly inside main RAM, or NULL when the span leaves RAM, a capture
 * must see each read, or a backend's colour target in RAM overlaps it (#3286: each MEM_R* then has
 * that target's pixels written back first): elsewhere MEM_R* has no side effect a plain load would
 * skip. */
static const uint8_t *ge_ram_span(uint32_t addr, uint32_t bytes) {
#ifdef SR_GE_VRAM_DECODER_CLI
    (void)addr; (void)bytes;
    return NULL;
#else
    const uint32_t phys = SR_PHYS(addr);
    if (g_ge_capture_active || phys < SR_RAM_BASE || phys >= SR_GUEST_RAM_END || bytes > SR_GUEST_RAM_END - phys ||
        ge_ram_target_overlaps(phys, bytes))
        return NULL;
    return SR_HOST_LINEAR(addr);
#endif
}

/* Whether a span lies inside one unswizzled VRAM view (the 0x040 and 0x044 windows), where
 * SR_HOST maps it to one run of host bytes, with no capture recording reads. A span holding the
 * word at 0x04084000 stays on the scalar path, whose ge_r32 reads it from VRAM as a span would,
 * not as the CPU's GE status word. */
#ifndef SR_GE_VRAM_DECODER_CLI
static int ge_vram_view_span(uint32_t addr, uint32_t bytes) {
    const uint32_t phys = SR_PHYS(addr);
    if (g_ge_capture_active || bytes == 0u || !sr_vram_cpu_aperture(addr) || ((phys >> 21) & 1u) ||
        (phys & 0x001FFFFFu) + (uint64_t)bytes > 0x00200000u)
        return 0;
    return !(addr <= 0x04084003u && (uint64_t)addr + bytes > 0x04084000u);
}
#endif

/* ge_ram_span, or else a span of ge_vram_view_span: pending GPU writes to it are materialized
 * once here, as sr_r32 does for each word. */
static const uint8_t *ge_read_span(uint32_t addr, uint32_t bytes) {
    const uint8_t *ram = ge_ram_span(addr, bytes);
    if (ram) return ram;
#ifdef SR_GE_VRAM_DECODER_CLI
    return NULL;
#else
    if (!ge_vram_view_span(addr, bytes)) return NULL;
    sr_guest_vram_read_prepare_bytes(addr, bytes);
    return SR_HOST(addr);
#endif
}

unsigned long g_ge_vertex_vram_spans;

/* A span of ge_read_span's VRAM views that the scalar MEM_R* loads of any bytes inside it would
 * read as they are: a load prepares only the bytes it reads (sr_guest_vram_read_prepare_bytes),
 * and the span overlaps no dirty software depth and nothing the renderer would collect
 * (vram_read_quiet), so neither does a load inside it. Those loads would still set
 * g_sr_vram_read_pending from what is pending, and so does this. Unlike ge_read_span, nothing
 * is collected: a span that needs it returns NULL and its loads collect what they read. */
static const uint8_t *ge_vram_quiet_bytes(uint32_t addr, uint32_t bytes) {
#ifdef SR_GE_VRAM_DECODER_CLI
    (void)addr; (void)bytes;
    return NULL;
#else
    if (!ge_vram_view_span(addr, bytes)) return NULL;
    if (g_sr_vram_read_pending) {
        const uint32_t canonical = sr_vram_cpu_address(addr);
        if (s_zbuf_guest_dirty && ge_zbuf_range_overlaps(canonical, bytes)) return NULL;
        if (s_gpu && s_gpu->vram_read &&
            !(s_gpu->vram_read_quiet && s_gpu->vram_read_quiet(canonical, bytes)))
            return NULL;
        ge_set_vram_read_pending(ge_vram_pending_now());
    }
    return SR_HOST(addr);
#endif
}

/* ge_vram_quiet_bytes for one vertex's span, counted in g_ge_vertex_vram_spans. */
static const uint8_t *ge_vram_quiet_span(uint32_t addr, uint32_t bytes) {
    const uint8_t *host = ge_vram_quiet_bytes(addr, bytes);
    if (host) g_ge_vertex_vram_spans++;
    return host;
}

/* Vertex attribute loads. A vertex's fields, morph targets included, all lie in
 * [addr, addr + stride). When that span is in main RAM (so outside the VRAM window) or is a
 * quiet VRAM span, and no capture is recording reads, each field is loaded straight from its
 * host bytes: the value the checked MEM_R* accessors return there, without a range and aperture
 * test, a call per field and, in VRAM, a read preparation per field. vtx_linear_begin decides it
 * once per vertex and vtx_linear_end turns it off. */
static const uint8_t *s_vtx_bytes;   /* the vertex's host bytes, or NULL: every load is MEM_R* */
static uint32_t s_vtx_addr;

static void vtx_linear_begin(uint32_t addr, const VFmt *v) {
    s_vtx_addr = addr;
    s_vtx_bytes = ge_ram_span(addr, (uint32_t)v->stride);
    if (!s_vtx_bytes) s_vtx_bytes = ge_vram_quiet_span(addr, (uint32_t)v->stride);
}
static void vtx_linear_end(void) { s_vtx_bytes = NULL; }

static inline uint8_t vtx_r8(uint32_t a) {
    return s_vtx_bytes ? s_vtx_bytes[a - s_vtx_addr] : MEM_R8(a);
}
static inline uint16_t vtx_r16(uint32_t a) {
    if (s_vtx_bytes) { uint16_t v; memcpy(&v, s_vtx_bytes + (a - s_vtx_addr), sizeof v); return v; }
    return MEM_R16(a);
}
static inline uint32_t vtx_r32(uint32_t a) {
    if (s_vtx_bytes) { uint32_t v; memcpy(&v, s_vtx_bytes + (a - s_vtx_addr), sizeof v); return v; }
    return MEM_R32(a);
}

/* Read position from a vertex. For transform-mode, all components are signed (model space).
 * For through-mode, x and y are screen pixels; z is a 16-bit unsigned depth (0..65535). */
/* Transform-mode fixed-point positions are normalized like the hardware: s8/128, s16/32768
 * (PPSSPP VertexDecoder Step_PosS8ToFloat/Step_PosS16ToFloat). Through-mode keeps raw screen
 * units (x/y signed, z unsigned depth). Reading transform-mode s16 unscaled made every
 * fixed-point model (briefing map, hangar geometry) 32768x too large. */
static void read_pos_one(uint32_t addr, const VFmt *v, float *x, float *y, float *z) {
    uint32_t a = addr + (uint32_t)v->pos_off;
    if (v->pos_fmt == 3) {
        uint32_t xi = vtx_r32(a), yi = vtx_r32(a+4), zi = vtx_r32(a+8);
        memcpy(x, &xi, 4); memcpy(y, &yi, 4); memcpy(z, &zi, 4);
        /* A float z in through mode is saturated to 0..65535 and loses its fraction, so
         * both renderers take one integer depth: the Vulkan path clips depth outside the
         * 16-bit range and rounds a fraction to the nearest step, where the software path
         * truncates it. A title may write any float there (a 2D overlay at z = -1.0 with
         * the depth test off). PSP-GE-THROUGHZ-001 (docs/HARDWARE_ORACLE.md, PSP-3000,
         * 2026-11-20) read the depth word a through-mode sprite stores: 0x0000 for z = -1.0,
         * -0.5, 0.0 and 0.5, 0x0001 for 1.5, and 0xffff for 65535.0, 65535.5, 65536.0,
         * 70000.0, +inf and the NaN 0x7fc00000; its 2026-11-10 run drew the sprite for each.
         * So an infinite or NaN z is drawn, where the non-finite vertex rule dropped it
         * before. Not measured, and kept at PPSSPP's rule: -inf, a negative NaN, any other
         * NaN (a signalling one included) take depth 0. Transform mode is untouched: its z
         * is a model coordinate. */
        if (v->through) {
            if (*z >= 65535.0f) *z = 65535.0f;
            else if (*z > 0.0f) *z = (float)(int)*z;
            else if (zi == 0x7fc00000u && s_raster_mutant != GE_RASTER_MUTANT_THROUGH_NAN_ZERO)
                *z = 65535.0f;
            else *z = 0.0f;   /* z <= 0, or a NaN other than 0x7fc00000 */
        }
    } else if (v->pos_fmt == 2) {
        if (v->through) {
            *x = (float)(int16_t)vtx_r16(a);
            *y = (float)(int16_t)vtx_r16(a+2);
            *z = (float)(uint16_t)vtx_r16(a+4);
        } else {
            *x = (float)(int16_t)vtx_r16(a)   * (1.0f / 32768.0f);
            *y = (float)(int16_t)vtx_r16(a+2) * (1.0f / 32768.0f);
            *z = (float)(int16_t)vtx_r16(a+4) * (1.0f / 32768.0f);
        }
    } else {
        if (v->through) {
            /* Triangles with 8-bit through positions draw nothing on a PSP (cell vf-thr-p8 of
             * PSP-GE-FAMILY-001, #5717). Reading every position as 0 leaves them no area, nor a
             * line or a sprite; through_points_drawn drops the points. */
            *x = *y = *z = 0.0f;
        } else {
            *x = (float)(int8_t)vtx_r8(a)   * (1.0f / 128.0f);
            *y = (float)(int8_t)vtx_r8(a+1) * (1.0f / 128.0f);
            *z = (float)(int8_t)vtx_r8(a+2) * (1.0f / 128.0f);
        }
    }
}

static void read_pos(uint32_t addr, const VFmt *v, float *x, float *y, float *z) {
    if (v->morph_n <= 1 || v->through) { read_pos_one(addr,v,x,y,z); return; }
    float ax=0.0f, ay=0.0f, az=0.0f;
    for (int i=0;i<v->morph_n;i++) {
        float tx,ty,tz,w=ge.morph_weight[i];
        read_pos_one(addr+(uint32_t)(i*v->one_stride),v,&tx,&ty,&tz);
        ax+=tx*w; ay+=ty*w; az+=tz*w;
    }
    *x=ax; *y=ay; *z=az;
}

/* Read texcoords. Through-mode: absolute texel coordinates, except that 8-bit ones count in
 * 1/128 of a texel (#5691, recorded on a PSP by pspautotests tests/gpu/vertices/texcoords).
 * Transform-mode: UNSIGNED u8
 * scaled by 1/128 and UNSIGNED u16 by 1/32768 (PPSSPP Step_TcU8ToFloat/Step_TcU16ToFloat).
 * Reading these as signed flips UVs >= half range (used for texture tiling: 1.0..2.0)
 * to small negatives, which sample the wrong texels. */
static void read_tc_one(uint32_t addr, const VFmt *v, float *u, float *tv) {
    uint32_t a = addr + (uint32_t)v->tc_off;
    if (v->tc_fmt == 3) {
        uint32_t ui = vtx_r32(a), vi = vtx_r32(a+4);
        memcpy(u, &ui, 4); memcpy(tv, &vi, 4);
    } else if (v->tc_fmt == 2) {
        if (v->through) {
            *u  = (float)(uint16_t)vtx_r16(a);
            *tv = (float)(uint16_t)vtx_r16(a+2);
        } else {
            *u  = (float)(uint16_t)vtx_r16(a)  * (1.0f / 32768.0f);
            *tv = (float)(uint16_t)vtx_r16(a+2) * (1.0f / 32768.0f);
        }
    } else {
        *u  = (float)vtx_r8(a)  * (1.0f / 128.0f);
        *tv = (float)vtx_r8(a+1) * (1.0f / 128.0f);
    }
}

static void read_tc(uint32_t addr, const VFmt *v, float *u, float *tv) {
    if (v->tc_off < 0) { *u=ge.last_uv[0]; *tv=ge.last_uv[1]; return; }
    if (v->morph_n <= 1 || v->through) { read_tc_one(addr,v,u,tv); return; }
    float au=0.0f,av=0.0f;
    for (int i=0;i<v->morph_n;i++) {
        float tu,tv1,w=ge.morph_weight[i];
        read_tc_one(addr+(uint32_t)(i*v->one_stride),v,&tu,&tv1);
        au+=tu*w; av+=tv1*w;
    }
    *u=au; *tv=av;
}

/* Read a vertex normal in model space. */
static void read_nrm_one(uint32_t addr, const VFmt *v, float *x, float *y, float *z) {
    uint32_t a = addr + (uint32_t)v->nrm_off;
    if (v->nrm_fmt == 3) {
        uint32_t xi = vtx_r32(a), yi = vtx_r32(a+4), zi = vtx_r32(a+8);
        memcpy(x, &xi, 4); memcpy(y, &yi, 4); memcpy(z, &zi, 4);
    } else if (v->nrm_fmt == 2) {
        *x = (float)(int16_t)vtx_r16(a)   * (1.0f / 32768.0f);
        *y = (float)(int16_t)vtx_r16(a+2) * (1.0f / 32768.0f);
        *z = (float)(int16_t)vtx_r16(a+4) * (1.0f / 32768.0f);
    } else {
        *x = (float)(int8_t)vtx_r8(a)   * (1.0f / 128.0f);
        *y = (float)(int8_t)vtx_r8(a+1) * (1.0f / 128.0f);
        *z = (float)(int8_t)vtx_r8(a+2) * (1.0f / 128.0f);
    }
}

static void read_raw_nrm(uint32_t addr, const VFmt *v, float *x, float *y, float *z) {
    if (v->nrm_off < 0) {
        *x = ge.last_normal[0]; *y = ge.last_normal[1]; *z = ge.last_normal[2];
    } else if (v->morph_n <= 1 || v->through) {
        read_nrm_one(addr,v,x,y,z);
    } else {
        float ax=0.0f,ay=0.0f,az=0.0f;
        for (int i=0;i<v->morph_n;i++) {
            float tx,ty,tz,w=ge.morph_weight[i];
            read_nrm_one(addr+(uint32_t)(i*v->one_stride),v,&tx,&ty,&tz);
            ax+=tx*w; ay+=ty*w; az+=tz*w;
        }
        *x=ax; *y=ay; *z=az;
    }
}

static void read_nrm(uint32_t addr, const VFmt *v, float *x, float *y, float *z) {
    read_raw_nrm(addr, v, x, y, z);
    if (ge.reverse_normal) { *x=-*x; *y=-*y; *z=-*z; }
}

/* Skinning weights: unsigned fixed-point, u8/128 and u16/32768 (PPSSPP VertexDecoder
 * Step_WeightsU8/U16), float raw. */
static void read_weights(uint32_t addr, const VFmt *v, float *w) {
    uint32_t a = addr + (uint32_t)v->w_off;
    for (int i = 0; i < v->w_n; i++) {
        if (v->w_fmt == 3) { uint32_t t = vtx_r32(a + 4u*(uint32_t)i); memcpy(&w[i], &t, 4); }
        else if (v->w_fmt == 2) w[i] = (float)vtx_r16(a + 2u*(uint32_t)i) * (1.0f / 32768.0f);
        else                    w[i] = (float)vtx_r8(a + (uint32_t)i)     * (1.0f / 128.0f);
    }
}

/* Convert a colour in PSP pixel format `psm` (0=5650,1=5551,2=4444,3=8888) read from `raw` into
 * 8-bit R,G,B,A. For 16-bit formats `raw` holds the 16-bit value; for 8888 the full 32 bits. */
static void unpack_color(uint32_t raw, int psm, int *r, int *g, int *b, int *a) {
    switch (psm & 3) {
        case 0: {
            int r5=(int)(raw&0x1F), g6=(int)((raw>>5)&0x3F), b5=(int)((raw>>11)&0x1F);
            *r=(r5<<3)|(r5>>2); *g=(g6<<2)|(g6>>4); *b=(b5<<3)|(b5>>2); *a=255; break;
        }
        case 1: {
            int r5=(int)(raw&0x1F), g5=(int)((raw>>5)&0x1F), b5=(int)((raw>>10)&0x1F);
            *r=(r5<<3)|(r5>>2); *g=(g5<<3)|(g5>>2); *b=(b5<<3)|(b5>>2); *a=(raw&0x8000)?255:0; break;
        }
        case 2: *r=(int)((raw&0xF)*17); *g=(int)(((raw>>4)&0xF)*17); *b=(int)(((raw>>8)&0xF)*17); *a=(int)(((raw>>12)&0xF)*17); break;
        default: *r=raw&0xFF; *g=(raw>>8)&0xFF; *b=(raw>>16)&0xFF; *a=(raw>>24)&0xFF; break;
    }
}

/* Read a vertex colour into 8-bit RGBA (col_fmt: 4=5650,5=5551,6=4444,7=8888). */
static void read_color_one(uint32_t addr, const VFmt *v, int *r, int *g, int *b, int *a) {
    if (v->col_off < 0) {
        if (ge.material_set || ge.material_alpha_set) {
            *r = ge.material_set ? (ge.material & 0xFF) : 255;
            *g = ge.material_set ? ((ge.material >> 8) & 0xFF) : 255;
            *b = ge.material_set ? ((ge.material >> 16) & 0xFF) : 255;
            *a = ge.material_alpha_set ? ge.material_alpha : 255;
        } else {
            *r=*g=*b=*a=255;
        }
        return;
    }
    uint32_t ca = addr + (uint32_t)v->col_off;
    if (v->col_fmt == 7) unpack_color(vtx_r32(ca), 3, r, g, b, a);
    else unpack_color(vtx_r16(ca), v->col_fmt - 4, r, g, b, a);
}

static void read_color(uint32_t addr, const VFmt *v, int *r, int *g, int *b, int *a) {
    if (v->col_off < 0 || v->morph_n <= 1 || v->through) {
        read_color_one(addr,v,r,g,b,a); return;
    }
    float c[4]={0,0,0,0};
    for (int i=0;i<v->morph_n;i++) {
        uint32_t ca=addr+(uint32_t)(i*v->one_stride+v->col_off);
        float w=ge.morph_weight[i], q[4];
        if (v->col_fmt==7) {
            uint32_t x=vtx_r32(ca);
            q[0]=(float)(x&255); q[1]=(float)((x>>8)&255);
            q[2]=(float)((x>>16)&255); q[3]=(float)((x>>24)&255);
        } else {
            uint32_t x=vtx_r16(ca);
            if (v->col_fmt==4) {
                q[0]=(float)(x&31)*(255.0f/31.0f); q[1]=(float)((x>>5)&63)*(255.0f/63.0f);
                q[2]=(float)((x>>11)&31)*(255.0f/31.0f); q[3]=255.0f;
            } else if (v->col_fmt==5) {
                q[0]=(float)(x&31)*(255.0f/31.0f); q[1]=(float)((x>>5)&31)*(255.0f/31.0f);
                q[2]=(float)((x>>10)&31)*(255.0f/31.0f); q[3]=(x&0x8000)?255.0f:0.0f;
            } else {
                q[0]=(float)(x&15)*17.0f; q[1]=(float)((x>>4)&15)*17.0f;
                q[2]=(float)((x>>8)&15)*17.0f; q[3]=(float)((x>>12)&15)*17.0f;
            }
        }
        for (int j=0;j<4;j++) c[j]+=q[j]*w;
    }
    int ci[4]={(int)c[0],(int)c[1],(int)c[2],(int)c[3]};
    for (int j=0;j<4;j++) if (ci[j]<0) ci[j]=0; else if (ci[j]>255) ci[j]=255;
    *r=ci[0]; *g=ci[1]; *b=ci[2]; *a=ci[3];
}

/* One vertex's raw fields, as the TNL offload (ge_tnl_try_prim) and the scene dump
 * (ge_scene_vertex) both consume them: position, normal, texcoord, the colour packed
 * R | G<<8 | B<<16 | A<<24, and the skinning weights when the format has any. Sharing it
 * keeps the dump showing exactly the vertices the offload read. */
static void read_packed_vertex(uint32_t a, const VFmt *vf, float *px, float *py, float *pz,
                               float *nx, float *ny, float *nz, float *u, float *v,
                               uint32_t *rgba, float *weights) {
    int r, g, b, al;
    vtx_linear_begin(a, vf);
    read_pos(a, vf, px, py, pz);
    read_nrm(a, vf, nx, ny, nz);
    read_tc(a, vf, u, v);
    read_color(a, vf, &r, &g, &b, &al);
    if (vf->w_n) read_weights(a, vf, weights);
    vtx_linear_end();
    *rgba = (uint32_t)(r & 0xFF) | ((uint32_t)(g & 0xFF) << 8) |
            ((uint32_t)(b & 0xFF) << 16) | ((uint32_t)(al & 0xFF) << 24);
}

/* Test-only (hle_thread_selftest): a deliberately wrong multi-CLUT rule, so the PSP-GE-MIP-002
 * cells are shown to fail under it. 0 is the measured rule. */
static int s_multi_clut_mutant;
void ge_test_set_multi_clut_mutant(int mutant) { s_multi_clut_mutant = mutant; }

/* The CLUT entry a texel index of mip level `level` reads. CLUTFORMAT's shift, mask and start
 * offset come first. With TEXMODE bit 8 set, level L then adds L << (bits per index): 16 L
 * entries for CLUT4 and 256 L for CLUT8, after the start offset (the two add). The entry
 * wraps in the 1 KiB of CLUT RAM, 256 8888 entries or 512 16-bit ones, so CLUT8 with an 8888
 * CLUT reads the same entry at every level, and CLUT16 always does (PSP-GE-MIP-002, #2031:
 * the ge-clut-mip cells, PSP-3000 boot 134). CLUT32 is unmeasured and follows CLUT16, whose
 * per-level step is also a whole number of CLUT RAMs. Whether the step comes before or after
 * the index mask is not decided by the cells: every index they mask is below the step. */
static uint32_t clut_index(uint32_t index, uint32_t level) {
    uint32_t shift = (ge.clut_fmt >> 2) & 0x1F;
    uint32_t mask  = (ge.clut_fmt >> 8) & 0xFF;
    uint32_t start = ((ge.clut_fmt >> 16) & 0x1F) << 4;
    uint32_t start_mask = (ge.clut_fmt & 3) == 3 ? 0xFFu : 0x1FFu;
    index = ((index >> shift) & mask) | (start & start_mask);
    if (ge.tex_multi_clut && level != 0u && (ge.tex_fmt == 4u || ge.tex_fmt == 5u)) {
        uint32_t step = level << (ge.tex_fmt == 4u ? 4u : 8u);
        if (s_multi_clut_mutant == 1) step = level << 4;       /* 16 L whatever the format */
        if (s_multi_clut_mutant == 2) index |= step;           /* OR with the start offset */
        else if (s_multi_clut_mutant != 3) index += step;      /* 3: no per-level step */
    }
    return index & start_mask;
}

/* Look up a CLUT entry (palette index of mip level `level` -> RGBA). */
static void clut_lookup(uint32_t index, uint32_t level, int *r, int *g, int *b, int *a) {
    index = clut_index(index, level);
    int epsm = ge.clut_fmt & 3;
    if (epsm == 3) { uint32_t raw; memcpy(&raw, &ge.clutram[index * 4], 4); unpack_color(raw, 3, r, g, b, a); }
    else           { uint16_t raw; memcpy(&raw, &ge.clutram[index * 2], 2); unpack_color(raw, epsm, r, g, b, a); }
}

unsigned long g_tex_samples = 0, g_tex_nonzero = 0;
static uint32_t s_ge_frame = 0;

/* ---- Movie frames (ge_shared.h, sr_video_frame_note) ------------------------------------------
 * The last GE_VIDEO_SPANS distinct spans a movie decoder wrote a picture to, each with the VBLANK
 * (s_ge_frame) it was last written in. Addresses are kept in the canonical form the VRAM write
 * hooks use, so a write through a VRAM mirror and a texture read of the same bytes compare. */
#define GE_VIDEO_SPANS 8
#define GE_VIDEO_RECENT_VBLANKS 120u
static struct { uint32_t lo, hi, frame; int used; } s_video_spans[GE_VIDEO_SPANS];

static uint32_t ge_video_canonical(uint32_t addr) {
    return sr_vram_cpu_aperture(addr) ? sr_vram_cpu_address(addr) : SR_PHYS(addr);
}

void sr_video_frame_note(uint32_t addr, uint32_t bytes) {
    if (!bytes) return;
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    const uint32_t lo = ge_video_canonical(addr);
    const uint32_t hi = lo + bytes < lo ? UINT32_MAX : lo + bytes;
    int slot = -1;
    for (int i = 0; i < GE_VIDEO_SPANS; i++) {
        if (s_video_spans[i].used && s_video_spans[i].lo == lo && s_video_spans[i].hi == hi) { slot = i; break; }
        if (slot < 0 && !s_video_spans[i].used) slot = i;
    }
    if (slot < 0) {   /* every slot holds another span: the one written longest ago gives way */
        slot = 0;
        for (int i = 1; i < GE_VIDEO_SPANS; i++)
            if (s_ge_frame - s_video_spans[i].frame > s_ge_frame - s_video_spans[slot].frame) slot = i;
    }
    s_video_spans[slot].lo = lo;
    s_video_spans[slot].hi = hi;
    s_video_spans[slot].frame = s_ge_frame;
    s_video_spans[slot].used = 1;
}

int sr_video_frame_recent(uint32_t addr, uint32_t bytes) {
    const uint32_t lo = ge_video_canonical(addr);
    const uint32_t hi = lo + (bytes ? bytes : 1u) < lo ? UINT32_MAX : lo + (bytes ? bytes : 1u);
    for (int i = 0; i < GE_VIDEO_SPANS; i++) {
        if (!s_video_spans[i].used || s_ge_frame - s_video_spans[i].frame > GE_VIDEO_RECENT_VBLANKS) continue;
        if (lo < s_video_spans[i].hi && s_video_spans[i].lo < hi) return 1;
    }
    return 0;
}

/* ---- The texture dump at a stop that ends the run (ge_shared.h, sr_texdump_exit_finish) ------- */
static void (*s_texdump_exit)(void);

void sr_texdump_exit_hook(void (*finish)(void)) { s_texdump_exit = finish; }

void sr_texdump_exit_finish(void) {
    ge_thread_gate(GE_THREAD_WAIT_END);
    void (*finish)(void) = s_texdump_exit;
    s_texdump_exit = NULL;
    if (finish) finish();
}
static int s_capture_configured = 0;
static uint32_t s_capture_frame = UINT32_MAX;
static uint32_t s_capture_frame_end = UINT32_MAX;
static unsigned long s_capture_min_prims = 1;
static unsigned long s_capture_total_prims = 0;
static int s_capture_done = 0;
static int s_capture_exit = 0;
static int s_capture_exit_due = 0;       /* SR_GE_CAPTURE_EXIT: the capture was written */
static int s_capture_exit_deferred = 0;  /* a scheduler loop polls ge_capture_exit_due */
static const char *s_capture_path = NULL;

int ge_capture_exit_due(void) {
    return s_capture_exit_due;
}

void ge_capture_exit_set_deferred(int deferred) {
    s_capture_exit_deferred = deferred != 0;
}

static void ge_capture_configure(void) {
    if (s_capture_configured) return;
    s_capture_configured = 1;
    const char *frame_text = getenv("SR_GE_CAPTURE_FRAME");
    if (!frame_text || !frame_text[0]) return;
    char *frame_end = NULL;
    unsigned long value = strtoul(frame_text, &frame_end, 10);
    if (value > UINT32_MAX || frame_end == frame_text) return;
    s_capture_frame = (uint32_t)value;
    s_capture_frame_end = s_capture_frame;
    if (*frame_end == '-') {
        char *range_end = NULL;
        unsigned long end_value = strtoul(frame_end + 1, &range_end, 10);
        if (end_value > UINT32_MAX || range_end == frame_end + 1 || *range_end != '\0' ||
            end_value < value) {
            s_capture_frame = UINT32_MAX;
            s_capture_frame_end = UINT32_MAX;
            return;
        }
        s_capture_frame_end = (uint32_t)end_value;
    } else if (*frame_end != '\0') {
        s_capture_frame = UINT32_MAX;
        s_capture_frame_end = UINT32_MAX;
        return;
    }
    s_capture_path = getenv("SR_GE_CAPTURE_PATH");
    if (!s_capture_path || !s_capture_path[0]) s_capture_path = "logs/ge_capture.ngef";
    const char *min_text = getenv("SR_GE_CAPTURE_MIN_PRIMS");
    if (min_text && min_text[0]) s_capture_min_prims = strtoul(min_text, NULL, 10);
    const char *exit_text = getenv("SR_GE_CAPTURE_EXIT");
    s_capture_exit = exit_text && exit_text[0] && strcmp(exit_text, "0") != 0;
    if (s_capture_frame_end == s_capture_frame) {
        fprintf(stderr, "GE_CAPTURE: armed frame=%" PRIu32 " min_prims=%lu path=%s\n",
                s_capture_frame, s_capture_min_prims, s_capture_path);
    } else {
        fprintf(stderr, "GE_CAPTURE: armed frames=%" PRIu32 "-%" PRIu32 " min_prims=%lu path=%s\n",
                s_capture_frame, s_capture_frame_end, s_capture_min_prims, s_capture_path);
    }
}

/* ---- Per-frame statistics (SR_GESTAT=1: print once per 60-vblank window, see ge_set_frame) ----
 * Used to diagnose "black screen" states: shows whether 3D geometry is being culled,
 * near-clipped, z-rejected, alpha-killed, or drawn. */
static struct {
    unsigned long tri2d, tri3d, spr2d, spr3d, cull, nearclip, zfail, afail, px2d, px3d, zrange;
    unsigned long mw_world, mw_view, mw_proj;   /* matrix data words captured */
    unsigned long blk3d;                        /* 3D pixels written with final RGB == 0 */
    uint32_t fbs[4]; unsigned long fbn[4];      /* distinct draw-buffer addrs hit + pixel counts */
    unsigned long fog0, fogfull, texa0;         /* full-fog pixels, no-fog pixels, alpha==0 texels */
    unsigned long skin, bonew;                  /* skinned (weighted) 3D prims, bone matrix writes */
    unsigned long deg3d;                        /* zero-area 3D triangles (zeroed/missing vertex data) */
    unsigned long nonfinite;                    /* primitives dropped for a non-finite position */
    unsigned long unrepresentable;              /* ... for a position past GE_RASTER_COORD_LIMIT */
    unsigned long gpuprim;                      /* primitives the GPU backend took (SR_GPU_GE) */
    unsigned long line3d;                       /* 3D line segments submitted (wireframe map etc.) */
} s_stat;

/* SR_GEMATW=1: trace the first view/proj matrix register writes (cursor + decoded value)
 * to distinguish "uploads never arrive" from "uploads land in the wrong slots". */
static void trace_mtx_write(const char *name, int cursor, uint32_t data) {
    static int on = -1, n = 0;
    if (on < 0) on = getenv("SR_GEMATW") ? 1 : 0;
    if (!on || n >= 120) return;
    n++;
    fprintf(stderr, "GEMATW f=%" PRIu32 " %s[%d] = 0x%06" PRIx32 " (%g)\n",
            s_ge_frame, name, cursor, data, decode_float24(data));
}
static void ge_snapshot_plain(const char *path);   /* defined near ge_snapshot below */

static int s_stat_on = -1;
static unsigned long s_ge_ms_acc = 0;   /* wall ms spent inside ge_run_list this stat window */
static unsigned long s_wall_last = 0;   /* wall ms at end of previous stat window */
static int s_in3d = 0;   /* current raster path is transform-mode (for px2d/px3d split) */
static int s_ashade = 0; /* per-window budget for alpha-test failure dumps (SR_GESTAT) */
static int s_pixwho_n = 0; /* per-window budget for SR_PIXWHO pixel-ownership dumps */
static int s_pxpass = 0; /* per-window budget for passing-3D-pixel dumps (SR_GESTAT) */
static int s_pxc = 0;    /* per-window budget for centre-pixel write traces (SR_GESTAT) */
static int s_neardump = 0; /* per-window budget for fully-near-clipped primitive dumps (SR_GESTAT) */
static int s_ge3d = 0;     /* per-window budget for per-3D-draw GE3D lines (SR_GESTAT) */
static uint32_t s_ge3d_sigs[48];  /* distinct draw signatures already printed this window */

/* ---- SR_RTRACE=1: exhaustive render trace ----
 * For the first SR_RTRACE_FRAMES (default 2) transform-mode frames of every 60-frame stat
 * window, logs ONE line per 3D draw call with the complete GE state plus per-reason
 * accept/drop counters (TRIDRW/TRIDRW+), and one line per triangle with clip-space coords,
 * screen-grid coords and acceptance flags (TRIDEC) — capped per draw, EXCEPT triangles whose
 * screen bbox covers the SR_PIXWHO probe pixel, which always log (drawn or dropped). */
static int s_rtrace = -1;            /* env flag, lazy init */
static int s_rt_fbudget = 2;         /* frames traced per window (SR_RTRACE_FRAMES) */
static int s_rt_frames = 0;          /* frames traced so far this window */
static uint32_t s_rt_cur_frame = 0xFFFFFFFFu;
static int s_rt_active = 0;          /* tracing the current frame */
static uint32_t s_rt_draw = 0;       /* global 3D draw sequence number */
static int s_rt_draws_f = 0;         /* draws logged this frame (cap) */

/* ---- SR_GE_TRANSITION_TRACE=<path>: narrow one-frame-corruption harness (issue #69) ----
 * Opt-in JSONL trace with one record per WEIGHTED GE_PRIM draw (skinned geometry only),
 * emitted at draw entry before any vertex work so the bad draw's full upload state is
 * captured even if rasterization drops it. Off by default; when off the per-draw cost is
 * a single cached-int check and there is no per-vertex work at all: the gate is probed
 * once (getenv + fopen) and cached, mirroring the SR_RTRACE lazy-static pattern above,
 * and matrix-write shadows are only maintained while armed (snapshotted at arm time).
 * Path "1" selects the default logs/ge_transition_trace.jsonl, mirroring the
 * SR_GE_CAPTURE_PATH default-path convention in ge_capture_configure().
 *
 * Each record carries the delivered-VBLANK frame index (s_ge_frame, set from s_vcount in
 * sr_vblank_tick), the frame-scoped draw ordinal, the GE list id + PRIM command address,
 * bone/world/view/proj matrices as BOTH most-recent guest writes and effective draw-time
 * state (they diverge on cursor-overflow discards and cross-list restores), the decoded
 * VTYPE (weight count uses wc+1 semantics), vertex/index bases, count, prim type, render
 * target, bound texture, a stable draw_id (FNV-1a over vtype+vbase+prim+count) so the
 * bad draw matches its first recovered equivalent, and non_finite, the number of
 * non-finite values among the four effective matrices (0 for a clean draw). See
 * tools/ge_transition_diff.py.
 *
 * Late-write records. This runtime executes a list when the guest enqueues it or advances
 * its stall address, which is EARLIER than the console's GE would read the same vertex and
 * index bytes. A guest that keeps writing a submitted vertex buffer, relying on the GE
 * lagging behind or on a stall it only sets on some paths, draws stale geometry here and
 * fresh geometry on the console. So the bytes each weighted draw read are hashed at draw
 * time and again at the next point the guest treats drawing as finished (a present, a
 * DrawSync wait, a completed ListSync; ge_transition_trace_check from hle.c). A changed
 * hash is one {"kind":"late_write"} record on the same trace naming the draw, the spans
 * and both hashes. A late write is a candidate, not proof: the console's GE may already
 * have consumed the bytes before the write landed. */
static int s_tr_enabled = -1;        /* -1=unprobed, 0=off, 1=on */
static FILE *s_tr_fp = NULL;
static uint32_t s_tr_ordinal_frame = 0xFFFFFFFFu;
static uint32_t s_tr_draw_ordinal = 0;   /* frame-scoped PRIM ordinal (all draws, any mode) */
static float s_tr_bone_w[96], s_tr_world_w[12], s_tr_view_w[12], s_tr_proj_w[16];
static unsigned long s_tr_bone_drop = 0, s_tr_world_drop = 0;
static unsigned long s_tr_view_drop = 0, s_tr_proj_drop = 0;

#define TR_WATCH_MAX 512
typedef struct {
    uint32_t frame, draw, draw_id, list, cmd;
    int prim, count;
    uint32_t vbase, ibase;
    uint32_t vlo, vhi;      /* vertex bytes the draw read: [vlo, vhi) */
    uint32_t ilo, ihi;      /* index bytes the draw read: [ilo, ihi); empty when not indexed */
    uint32_t hash;          /* FNV-1a over index bytes then vertex bytes, at draw time */
} TrWatch;
static TrWatch s_tr_watch[TR_WATCH_MAX];
static int s_tr_watch_n = 0;
static unsigned long s_tr_watch_dropped = 0;
static uint32_t index_value(uint32_t ibase, int idxfmt, int i);   /* defined with the vertex fetch */

static uint32_t ge_tr_hash_span(uint32_t h, uint32_t lo, uint32_t hi) {
    if (hi <= lo || !sr_guest_span_readable_current(lo, hi - lo)) return h;
    const uint8_t *p = (const uint8_t *)SR_HOST(lo);
    for (uint32_t i = 0; i < hi - lo; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static uint32_t ge_tr_watch_hash(const TrWatch *w) {
    uint32_t h = 2166136261u;
    h = ge_tr_hash_span(h, w->ilo, w->ihi);
    return ge_tr_hash_span(h, w->vlo, w->vhi);
}

/* Remember the bytes one weighted draw read, hashed now; checked by ge_transition_trace_check. */
static void ge_transition_watch_note(uint32_t ordinal, uint32_t draw_id, int type, int count,
                                     const VFmt *vf, uint32_t list_addr, uint32_t cmd_addr,
                                     uint32_t vbase, uint32_t ibase) {
    if (count <= 0 || vf->stride <= 0) return;
    if (s_tr_watch_n >= TR_WATCH_MAX) { s_tr_watch_dropped++; return; }
    TrWatch *w = &s_tr_watch[s_tr_watch_n];
    memset(w, 0, sizeof(*w));
    w->frame = s_ge_frame; w->draw = ordinal; w->draw_id = draw_id;
    w->list = list_addr; w->cmd = cmd_addr; w->prim = type; w->count = count;
    w->vbase = vbase; w->ibase = ibase;
    int idxfmt = (int)((ge.vtype >> 11) & 3);
    uint32_t stride = (uint32_t)vf->stride;
    if (idxfmt) {
        uint32_t ibytes = (uint32_t)count << (idxfmt - 1);
        w->ilo = ibase; w->ihi = ibase + ibytes;
        if (!sr_guest_span_readable(ibase, ibytes)) { s_tr_watch_n++; w->hash = ge_tr_watch_hash(w); return; }
        uint32_t lo = 0xFFFFFFFFu, hi = 0;
        for (int i = 0; i < count; i++) {
            uint32_t v = index_value(ibase, idxfmt, i);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        w->vlo = vbase + lo * stride; w->vhi = vbase + (hi + 1u) * stride;
    } else {
        w->vlo = vbase; w->vhi = vbase + (uint32_t)count * stride;
    }
    w->hash = ge_tr_watch_hash(w);
    s_tr_watch_n++;
}

void ge_transition_trace_check(const char *why, uint32_t vcount) {
    if (s_tr_enabled <= 0) return;
    for (int i = 0; i < s_tr_watch_n; i++) {
        const TrWatch *w = &s_tr_watch[i];
        uint32_t now = ge_tr_watch_hash(w);
        if (now == w->hash) continue;
        fprintf(s_tr_fp,
                "{\"kind\":\"late_write\",\"frame\":%" PRIu32 ",\"draw\":%" PRIu32 ",\"draw_id\":\"%08" PRIx32 "\","
                "\"list\":\"0x%08" PRIx32 "\",\"cmd\":\"0x%08" PRIx32 "\",\"prim\":%d,\"count\":%d,"
                "\"vbase\":\"0x%08" PRIx32 "\",\"ibase\":\"0x%08" PRIx32 "\","
                "\"vertex_span\":[\"0x%08" PRIx32 "\",\"0x%08" PRIx32 "\"],\"index_span\":[\"0x%08" PRIx32 "\",\"0x%08" PRIx32 "\"],"
                "\"hash_at_draw\":\"%08" PRIx32 "\",\"hash_at_check\":\"%08" PRIx32 "\",\"check\":\"%s\",\"check_vblank\":%" PRIu32 "}\n",
                w->frame, w->draw, w->draw_id, w->list, w->cmd, w->prim, w->count, w->vbase, w->ibase,
                w->vlo, w->vhi, w->ilo, w->ihi, w->hash, now, why, vcount);
        fprintf(stderr, "GE_LATE_WRITE frame=%" PRIu32 " draw=%" PRIu32 " draw_id=%08" PRIx32 " list=0x%08" PRIx32 " cmd=0x%08" PRIx32 " "
                "span=0x%08" PRIx32 "-0x%08" PRIx32 " check=%s vbl=%" PRIu32 "\n",
                w->frame, w->draw, w->draw_id, w->list, w->cmd, w->vlo, w->vhi, why, vcount);
    }
    if (s_tr_watch_dropped) {
        fprintf(stderr, "GE_LATE_WRITE: %lu weighted draw(s) not watched (ring of %d full) before check=%s vbl=%" PRIu32 "\n",
                s_tr_watch_dropped, TR_WATCH_MAX, why, vcount);
        s_tr_watch_dropped = 0;
    }
    fflush(s_tr_fp);
    s_tr_watch_n = 0;
}

/* Snapshot effective state as the write history baseline. Pre-arm guest writes are
 * unknowable, so records before the first post-arm matrix upload show written values
 * equal to the arm-time effective state; later uploads update both sides. */
static void ge_transition_trace_sync_written(void) {
    memcpy(s_tr_bone_w, ge.bone, sizeof(s_tr_bone_w));
    memcpy(s_tr_world_w, ge.world, sizeof(s_tr_world_w));
    memcpy(s_tr_view_w, ge.view, sizeof(s_tr_view_w));
    memcpy(s_tr_proj_w, ge.proj, sizeof(s_tr_proj_w));
}

static void ge_transition_trace_configure(void) {
    if (s_tr_enabled >= 0) return;
    s_tr_enabled = 0;
    const char *path = getenv("SR_GE_TRANSITION_TRACE");
    if (!path || !path[0] || strcmp(path, "0") == 0) return;
    if (strcmp(path, "1") == 0) path = "logs/ge_transition_trace.jsonl";
    s_tr_fp = fopen(path, "w");
    if (!s_tr_fp) {
        fprintf(stderr, "GE_TRANSITION_TRACE: cannot open '%s'\n", path);
        return;
    }
    ge_transition_trace_sync_written();
    s_tr_enabled = 1;
    fprintf(stderr, "GE_TRANSITION_TRACE: armed path=%s\n", path);
}

static uint32_t ge_fb_addr(void);   /* defined with the framebuffer accessors below */

/* Set by hle.c only while its SR_MPEGAV measurement runs (#279): each textured GE_PRIM reports
 * its level-0 texture and its render target, so a movie picture a title composites through
 * the GE can be followed to the flip that shows it. NULL otherwise, so a draw pays one test. */
void (*sr_ge_texture_sample_hook)(uint32_t tex_addr, uint32_t tex_bufw, uint32_t tex_h,
                                  uint32_t tex_fmt, uint32_t fb_addr, uint32_t fb_stride,
                                  uint32_t fb_fmt);
static uint32_t ge_transition_hash_u32(uint32_t h, uint32_t w) {
    for (int i = 0; i < 4; i++) {
        h ^= (w >> (8 * i)) & 0xFFu;
        h *= 16777619u;
    }
    return h;
}

/* Stable draw identity: FNV-1a over VTYPE + vertex base + prim type + count. */
static uint32_t ge_transition_draw_id(uint32_t vtype, uint32_t vbase, int prim, int count) {
    uint32_t h = 2166136261u;
    h = ge_transition_hash_u32(h, vtype);
    h = ge_transition_hash_u32(h, vbase);
    h = ge_transition_hash_u32(h, (uint32_t)prim);
    h = ge_transition_hash_u32(h, (uint32_t)count);
    return h;
}

/* One JSON-safe number. printf renders a non-finite float as `-nan(ind)` or
 * `inf`, neither of which is JSON, so a real #69 trace aborted
 * tools/ge_transition_diff.py at the first corrupted bone matrix. Non-finite
 * values are emitted as JSON `null`; the diff tool treats a null as a value
 * that differs from every finite one and flags it as NON_FINITE. Finite values
 * keep the exact `%.9g` rendering they always had, so existing traces of
 * uncorrupted frames are unchanged. */
static void ge_json_float(FILE *fp, float v) {
    if (isfinite(v)) fprintf(fp, "%.9g", v);
    else fputs("null", fp);
}

static void ge_transition_trace_floats(FILE *fp, const float *v, int n) {
    for (int i = 0; i < n; i++) {
        if (i) fputc(',', fp);
        ge_json_float(fp, v[i]);
    }
}

/* Non-finite values among the four EFFECTIVE matrices, so one record carries the
 * count the GE drops this draw from. It joins the two halves of a corruption
 * report that otherwise live in different files: the SR_NAN_TRAP line naming the
 * instruction that produced the bad value (same vblank) and the trace record
 * naming the draw that could not be drawn. Without it, the count is found only by
 * counting nulls by hand. */
static int ge_transition_trace_nonfinite(void) {
    const float *v[4] = { ge.bone, ge.world, ge.view, ge.proj };
    const int len[4] = { 96, 12, 12, 16 };
    int n = 0;
    for (int m = 0; m < 4; m++)
        for (int i = 0; i < len[m]; i++)
            if (!isfinite(v[m][i])) n++;
    return n;
}

static void ge_transition_trace_draw(int type, int count, const VFmt *vf, unsigned long prim_index,
                                     uint32_t list_addr, uint32_t cmd_addr,
                                     uint32_t vbase, uint32_t ibase) {
    if (s_tr_enabled < 0) ge_transition_trace_configure();
    if (!s_tr_enabled) return;
    if (s_ge_frame != s_tr_ordinal_frame) {
        s_tr_ordinal_frame = s_ge_frame;
        s_tr_draw_ordinal = 0;
    }
    uint32_t ordinal = s_tr_draw_ordinal++;
    if (!vf->w_n) return;   /* narrow harness: weighted (skinned) draws only */
    int wt = (int)((ge.vtype >> 9) & 3);
    int wc = (int)((ge.vtype >> 14) & 7);
    FILE *fp = s_tr_fp;
    uint32_t draw_id = ge_transition_draw_id(ge.vtype, vbase, type, count);
    fprintf(fp,
            "{\"frame\":%" PRIu32 ",\"draw\":%" PRIu32 ",\"prim_index\":%lu,"
            "\"list\":\"0x%08" PRIx32 "\",\"cmd\":\"0x%08" PRIx32 "\","
            "\"prim\":%d,\"count\":%d,"
            "\"vtype\":\"0x%06" PRIx32 "\","
            "\"w_fmt\":%d,\"w_count\":%d,\"tc_fmt\":%d,\"col_fmt\":%d,"
            "\"nrm_fmt\":%d,\"pos_fmt\":%d,\"idx_fmt\":%d,\"morph_n\":%d,\"through\":%d,"
            "\"vbase\":\"0x%08" PRIx32 "\",\"ibase\":\"0x%08" PRIx32 "\","
            "\"fb_ptr\":\"0x%08" PRIx32 "\",\"fb_stride\":%" PRIu32 ",\"fb_fmt\":%" PRIu32 ","
            "\"tex_enable\":%d,\"tex_addr\":\"0x%08" PRIx32 "\",\"tex_fmt\":%" PRIu32 ","
            "\"draw_id\":\"%08" PRIx32 "\","
            "\"bone_cursor\":%d,\"world_cursor\":%d,\"view_cursor\":%d,\"proj_cursor\":%d,"
            "\"bone_dropped\":%lu,\"world_dropped\":%lu,\"view_dropped\":%lu,\"proj_dropped\":%lu,",
            s_ge_frame, ordinal, prim_index,
            list_addr, cmd_addr,
            type, count,
            ge.vtype & 0xFFFFFFu,
            wt, wt ? wc + 1 : 0, vf->tc_fmt, vf->col_fmt,
            vf->nrm_fmt, vf->pos_fmt, (int)((ge.vtype >> 11) & 3), vf->morph_n, vf->through,
            vbase, ibase,
            ge_fb_addr(), ge.fbw ? ge.fbw : 512, ge.fbfmt & 3,
            ge.tex_enable, ge.tex_addr, ge.tex_fmt & 0xFu,
            draw_id,
            ge.bone_num, ge.world_num, ge.view_num, ge.proj_num,
            s_tr_bone_drop, s_tr_world_drop, s_tr_view_drop, s_tr_proj_drop);
    fprintf(fp, "\"bone_written\":[");
    ge_transition_trace_floats(fp, s_tr_bone_w, 96);
    fprintf(fp, "],\"bone_effective\":[");
    ge_transition_trace_floats(fp, ge.bone, 96);
    fprintf(fp, "],\"world_written\":[");
    ge_transition_trace_floats(fp, s_tr_world_w, 12);
    fprintf(fp, "],\"world_effective\":[");
    ge_transition_trace_floats(fp, ge.world, 12);
    fprintf(fp, "],\"view_written\":[");
    ge_transition_trace_floats(fp, s_tr_view_w, 12);
    fprintf(fp, "],\"view_effective\":[");
    ge_transition_trace_floats(fp, ge.view, 12);
    fprintf(fp, "],\"proj_written\":[");
    ge_transition_trace_floats(fp, s_tr_proj_w, 16);
    fprintf(fp, "],\"proj_effective\":[");
    ge_transition_trace_floats(fp, ge.proj, 16);
    fprintf(fp, "],\"non_finite\":%d}\n", ge_transition_trace_nonfinite());
    fflush(fp);   /* keep each record crash-safe; this path is opt-in only */
    ge_transition_watch_note(ordinal, draw_id, type, count, vf, list_addr, cmd_addr, vbase, ibase);
}

/* Per-texture alpha-test outcome counters for transform-mode fragments (SR_GESTAT). Shows which
 * textures a scene's 3D actually samples and which of them the alpha test eats. */
#define ATEX_N 16
static struct { uint32_t addr; unsigned long fail, pass; } s_atex[ATEX_N];
static void atex_note(uint32_t addr, int pass) {
    for (int i = 0; i < ATEX_N; i++) {
        if (s_atex[i].addr == addr || (s_atex[i].fail | s_atex[i].pass) == 0) {
            s_atex[i].addr = addr;
            if (pass) s_atex[i].pass++; else s_atex[i].fail++;
            return;
        }
    }
}
static void stat_zfail(void) { s_stat.zfail++; }

/* Through-mode primitives honour the depth test like the hardware; SR_NO2DZ=1 disables
 * that for bisecting bad-depth-state symptoms. */
static int thru_ztest(void) {
    static int no2dz = -1;
    if (no2dz < 0) no2dz = getenv("SR_NO2DZ") ? 1 : 0;
    return ge.ztest_enable && !no2dz;
}

static void tnl_gestat_print(uint32_t frame);   /* the GPU T&L section */

static void ge_scene_frame_begins(uint32_t frame);

void ge_set_frame(uint32_t frame) {
    ge_thread_gate(GE_THREAD_WAIT_VBLANK);
    ge_capture_configure();
    ge_transition_trace_configure();
    /* Arm the opt-in instruction trace and store watch, then carry the delivered vblank
     * into both diagnostics. Their environment probes are cached and inert when unset. */
    sr_trace_window_configure();
    sr_trace_note_frame(frame);
    sr_watch_configure();
    sr_watch_note_vblank(frame);
    if (ge_capture_active() && frame != s_ge_frame) {
        int boundary_ok = !s_gpu || !s_gpu->capture_boundary || s_gpu->capture_boundary();
        if (!boundary_ok) {
            fprintf(stderr, "GE_CAPTURE: final GPU boundary materialization failed\n");
            ge_capture_abort();
        } else if (s_capture_total_prims < s_capture_min_prims) {
            fprintf(stderr, "GE_CAPTURE: skipped frame=%" PRIu32 " prims=%lu below minimum=%lu\n",
                    s_ge_frame, s_capture_total_prims, s_capture_min_prims);
            ge_capture_abort();
        } else {
            s_capture_done = ge_capture_end(&ge);
            if (s_capture_done && s_capture_exit) {
                /* The capture is what this run was for. A scheduler run ends at its next
                 * boundary (ge_capture_exit_due, which the driver's stop check polls), so the
                 * driver's teardown and every atexit handler run (#1377). With no scheduler
                 * loop to return to, the run ends here, still through exit(). */
                s_capture_exit_due = 1;
                if (!s_capture_exit_deferred) {
                    sr_perf_shutdown();
                    exit(0);
                }
            }
        }
    }
    ge_scene_frame_begins(frame);
    s_ge_frame = frame;
    if (s_stat_on < 0) s_stat_on = getenv("SR_GESTAT") ? 1 : 0;
    /* A window closes on the first delivered vblank at or past each multiple of 60 and
     * is labelled with that vblank: `frame` is VCOUNT, which can step over the multiple
     * (59 -> 61) or repeat (61, 61) when the scheduler services a coalesced batch, so an
     * exact `frame % 60 == 0` test lost the window or emitted an empty duplicate. */
    static uint32_t stat_window = 0;
    if (s_stat_on && sr_vcount_window_crossed(frame, 60u, &stat_window)) {
        unsigned long now = wall_ms();
        fprintf(stderr,
            "GESTAT f=%" PRIu32 " wall=%lums ge=%lums tri2d=%lu tri3d=%lu spr2d=%lu spr3d=%lu cull=%lu near=%lu zfail=%lu afail=%lu px2d=%lu px3d=%lu mw=%lu/%lu/%lu\n",
            frame, now - s_wall_last, s_ge_ms_acc,
            s_stat.tri2d, s_stat.tri3d, s_stat.spr2d, s_stat.spr3d,
            s_stat.cull, s_stat.nearclip, s_stat.zfail, s_stat.afail, s_stat.px2d, s_stat.px3d,
            s_stat.mw_world, s_stat.mw_view, s_stat.mw_proj);
        s_wall_last = now;
        s_ge_ms_acc = 0;
        tnl_gestat_print(frame);
        /* vcache_*: this window's per-draw vertex cache hits, misses and bypasses (ge_shared.h). */
        static unsigned long vcache_hits_last, vcache_misses_last, vcache_bypasses_last;
        unsigned long vcache_hits = g_ge_vertex_cache_hits - vcache_hits_last;
        unsigned long vcache_misses = g_ge_vertex_cache_misses - vcache_misses_last;
        unsigned long vcache_bypasses = g_ge_vertex_cache_bypasses - vcache_bypasses_last;
        vcache_hits_last = g_ge_vertex_cache_hits;
        vcache_misses_last = g_ge_vertex_cache_misses;
        vcache_bypasses_last = g_ge_vertex_cache_bypasses;
        fprintf(stderr,
            "GESTAT+ f=%" PRIu32 " blk3d=%lu skin=%lu bonew=%lu deg3d=%lu line3d=%lu nonfinite=%lu unrepresentable=%lu gpuprim=%lu vcache_hits=%lu vcache_misses=%lu vcache_bypasses=%lu zrange=%lu zr=[%" PRIu32 ",%" PRIu32 "] fmt=%" PRIu32 " zbp=0x%08" PRIx32 " fb=[0x%08" PRIx32 ":%lu 0x%08" PRIx32 ":%lu 0x%08" PRIx32 ":%lu 0x%08" PRIx32 ":%lu]\n",
            frame, s_stat.blk3d, s_stat.skin, s_stat.bonew, s_stat.deg3d, s_stat.line3d, s_stat.nonfinite, s_stat.unrepresentable, s_stat.gpuprim,
            vcache_hits, vcache_misses, vcache_bypasses, s_stat.zrange, ge.minz, ge.maxz, ge.fbfmt, ge.zbp,
            s_stat.fbs[0], s_stat.fbn[0], s_stat.fbs[1], s_stat.fbn[1],
            s_stat.fbs[2], s_stat.fbn[2], s_stat.fbs[3], s_stat.fbn[3]);
        fprintf(stderr,
            "GESTAT* f=%" PRIu32 " fog0=%lu fogfull=%lu texa0=%lu/%lu atest=%d/0x%06" PRIx32 " fogc=0x%06" PRIx32 " fend=%g fslope=%g vp=(%.4g,%.4g,%.4g,%.4g) off=(%.4g,%.4g)\n",
            frame, s_stat.fog0, s_stat.fogfull, s_stat.texa0, g_tex_samples,
            ge.atest_enable, ge.atest, ge.fog_color, ge.fog_end, ge.fog_slope,
            decode_float24(ge.viewport_raw[0]), decode_float24(ge.viewport_raw[3]),
            decode_float24(ge.viewport_raw[1]), decode_float24(ge.viewport_raw[4]),
            (float)(ge.offsetx & 0xFFFF) / 16.0f, (float)(ge.offsety & 0xFFFF) / 16.0f);
        for (int i = 0; i < ATEX_N; i++) {
            if (s_atex[i].fail + s_atex[i].pass < 500) continue;
            fprintf(stderr, "ATEX f=%" PRIu32 " addr=0x%08" PRIx32 " fail=%lu pass=%lu\n",
                    frame, s_atex[i].addr, s_atex[i].fail, s_atex[i].pass);
        }
        memset(s_atex, 0, sizeof(s_atex));
        s_ashade = 0;
        s_pxpass = 0;
        s_pxc = 0;
        s_neardump = 0;
        s_ge3d = 0;
        s_pixwho_n = 0;
        s_rt_frames = 0;
        memset(&s_stat, 0, sizeof(s_stat));
        /* SR_FBSNAP=1: dump the current GE framebuffer once per stat window (max 40 files,
         * or SR_FBSNAP=<n> for a custom cap) so misrendered scenes can be inspected
         * pixel-exactly alongside the trace. */
        {
            static int fbsnap = -1; static int nsnap = 0;
            if (fbsnap < 0) {
                const char *fs = getenv("SR_FBSNAP");
                fbsnap = 0;
                if (fs && fs[0]) { fbsnap = atoi(fs); if (fbsnap < 2) fbsnap = 40; }
            }
            if (fbsnap && nsnap < fbsnap) {
                char sp[96];
                snprintf(sp, sizeof(sp), "snap_f%05" PRIu32 ".ppm", frame);
                ge_snapshot_plain(sp);
                nsnap++;
            }
        }
    }
}

static uint32_t texel_offset(uint32_t row_pitch_pixels, uint32_t u, uint32_t v, uint32_t texel_bits) {
    if (!ge.tex_swizzle) {
        /* A linear texture's rows are whole 16-byte lines (ge_tex_row_bytes). */
        return v * ge_tex_row_bytes(row_pitch_pixels, texel_bits) + ((u * texel_bits) >> 3);
    }

    /* PPSSPP Software/Sampler.cpp GetPixelDataOffset() */
    const uint32_t tile_bits = 32, tiles_x = 4, tiles_y = 8;
    uint32_t texels_per_tile = tile_bits / texel_bits;
    uint32_t tile_u   = u / texels_per_tile;
    uint32_t tile_idx = (v % tiles_y) * tiles_x
        + (v / tiles_y) * ((row_pitch_pixels * texel_bits / tile_bits) * tiles_y)
        + (tile_u % tiles_x)
        + (tile_u / tiles_x) * (tiles_x * tiles_y);
    return tile_idx * (tile_bits >> 3) + (((u % texels_per_tile) * texel_bits) >> 3);
}

static int tex_coord(int v, int size, int clamp_mode) {
    if (size <= 0) return 0;
    if (clamp_mode) {
        const int last = ge_tex_fetch_size(size) - 1;
        return v < 0 ? 0 : v > last ? last : v;
    }
    return v & (size - 1) & (GE_TEX_FETCH_MAX - 1);
}

/* ---- DXT block decode (PSP layout: 2-bit index lines FIRST, then the two 565 colors;
 * DXT3/5 append their alpha sub-block AFTER the color sub-block, the reverse of PC DXT).
 * MEASURED on a PSP-3000 (PSP-GE-FAMILY-001, 2026-12-23, 384 texels of 24 generated blocks):
 * a colour endpoint holds red in its HIGH five bits and blue in the low five, the reverse of
 * the 5650 texture and frame-buffer format, and its missing low bits are 0, not repeated high
 * bits; the 1/3-2/3 and 1/2 mixes truncate; and in all three formats a block whose first
 * colour is not above its second has three colours and black. DXT3's alpha is the nibble << 4.
 * DXT textures are never swizzled: the 4x4 block tiling IS the storage layout. */

static void dxt_endpoint(uint16_t c, int *r, int *g, int *b) {
    *r = (c >> 8) & 0xF8;
    *g = (c >> 3) & 0xFC;
    *b = (c << 3) & 0xF8;
}

static void dxt_color_block(uint32_t base, uint32_t x, uint32_t y,
                            int *r, int *g, int *b, int *a) {
    /* base points at the 8-byte color sub-block: u8 lines[4]; u16 color1; u16 color2 */
    uint16_t c1 = MEM_R16(base + 4), c2 = MEM_R16(base + 6);
    int idx = (MEM_R8(base + y) >> (x * 2)) & 3;
    int r1, g1, b1, r2, g2, b2;
    dxt_endpoint(c1, &r1, &g1, &b1);
    dxt_endpoint(c2, &r2, &g2, &b2);
    *a = 255;
    switch (idx) {
        case 0: *r = r1; *g = g1; *b = b1; break;
        case 1: *r = r2; *g = g2; *b = b2; break;
        case 2:
            if (c1 > c2) { *r = (r1*2+r2)/3; *g = (g1*2+g2)/3; *b = (b1*2+b2)/3; }
            else         { *r = (r1+r2)/2;   *g = (g1+g2)/2;   *b = (b1+b2)/2; }
            break;
        default:
            if (c1 > c2) { *r = (r1+r2*2)/3; *g = (g1+g2*2)/3; *b = (b1+b2*2)/3; }
            else         { *r = 0; *g = 0; *b = 0; *a = 0; }   /* DXT1 punch-through; DXT3/5 set a */
            break;
    }
}

static void sample_dxt(uint32_t base, uint32_t stride, uint32_t u, uint32_t v,
                       int *r, int *g, int *b, int *a) {
    uint32_t bpr = (stride / 4 ? stride / 4 : 1);        /* blocks per row */
    uint32_t bsize = ge.tex_fmt == 8 ? 8u : 16u;
    uint32_t block = base + ((v / 4) * bpr + (u / 4)) * bsize;
    uint32_t x = u & 3, y = v & 3;
    dxt_color_block(block, x, y, r, g, b, a);
    if (ge.tex_fmt == 9) {           /* DXT3: 4-bit explicit alpha, u16 per row */
        int av = (MEM_R16(block + 8 + y * 2) >> (x * 4)) & 0xF;
        *a = av << 4;
    } else if (ge.tex_fmt == 10) {   /* DXT5: interpolated alpha, endpoints at block end */
        uint64_t bits = (uint64_t)MEM_R32(block + 8) | ((uint64_t)MEM_R16(block + 12) << 32);
        int code = (int)(bits >> (3 * (y * 4 + x))) & 7;
        int a0 = MEM_R8(block + 14), a1 = MEM_R8(block + 15);
        if      (code == 0) *a = a0;
        else if (code == 1) *a = a1;
        else if (a0 > a1)   *a = ((8 - code) * a0 + (code - 1) * a1) / 7;
        else if (code == 6) *a = 0;
        else if (code == 7) *a = 255;
        else                *a = ((6 - code) * a0 + (code - 1) * a1) / 5;
    }
}

/* One texture level as the sampler addresses it. Format, swizzle, CLUT and wrap are
 * shared by every level; address, buffer width and size are per level (#1373). */
typedef struct TexLevel { uint32_t addr, bufw; int w, h; uint32_t level; } TexLevel;

/* Level 0 is the TEXADDR0/TEXBUFWIDTH0/TEXSIZE0 state every other GE path reads. */
static TexLevel tex_level(uint32_t level) {
    TexLevel t;
    if (level == 0u || level > 7u) {
        t.addr = ge.tex_addr; t.bufw = ge.tex_bufw; t.w = ge.tex_w; t.h = ge.tex_h;
    } else {
        t.addr = ge.tex_mip_addr[level - 1u];
        t.bufw = ge.tex_mip_bufw[level - 1u];
        t.w = 1 << ge.tex_mip_wlog2[level - 1u];
        t.h = 1 << ge.tex_mip_hlog2[level - 1u];
    }
    t.level = level > 7u ? 0u : level;
    return t;
}

/* A level as a decode or a capture walks it: the texels the sampler can read (ge_tex_fetch_size),
 * at the pitch the declared width gives. The standalone VRAM decoder shows whole surfaces. */
static TexLevel tex_level_fetched(uint32_t level) {
    TexLevel t = tex_level(level);
    if (!t.bufw) t.bufw = (uint32_t)t.w;
#ifndef SR_GE_VRAM_DECODER_CLI
    t.w = ge_tex_fetch_size(t.w);
    t.h = ge_tex_fetch_size(t.h);
#endif
    return t;
}

#ifndef SR_GE_VRAM_DECODER_CLI
static const uint32_t capture_tex_bits[] = {16, 16, 16, 32, 4, 8, 16, 32};

static int capture_texture_layout(const TexLevel *t, uint32_t level) {
    return level <= 7u && ge.tex_fmt <= 10u && t->w > 0 && t->h > 0 &&
           t->w <= 512 && t->h <= 512 && t->bufw <= 0xFFFFu;
}

static uint32_t capture_dxt_offset(uint32_t stride, uint32_t x, uint32_t y) {
    uint32_t bpr = stride / 4u;
    return ((y / 4u) * (bpr ? bpr : 1u) + x / 4u) * (ge.tex_fmt == 8u ? 8u : 16u);
}

static uint32_t capture_dxt_bytes(uint32_t rows) {
    if (ge.tex_fmt == 8u) return 8u;
    return ge.tex_fmt == 9u ? 8u + rows * 2u : 16u;
}

GeCaptureTextureStorage ge_capture_texture_storage(uint32_t level) {
    const TexLevel t = tex_level_fetched(level);
    if (!capture_texture_layout(&t, level)) return GE_CAPTURE_TEXTURE_INVALID;
    const uint32_t stride = t.bufw ? t.bufw : (uint32_t)t.w;
    uint32_t extent = 0;
    if (ge.tex_fmt >= 8u) {
        const uint32_t last_row = (uint32_t)t.h - 1u;
        extent = capture_dxt_offset(stride, (uint32_t)t.w - 1u, last_row) +
                 capture_dxt_bytes((last_row % 4u) + 1u);
    } else {
        const uint32_t bits = capture_tex_bits[ge.tex_fmt];
        /* A narrow swizzled pitch can put an earlier row beyond the final row. */
        for (uint32_t y = 0; y < (uint32_t)t.h; ++y) {
            const uint32_t end = texel_offset(stride, (uint32_t)t.w - 1u, y, bits) +
                                 (bits < 8u ? 1u : bits / 8u);
            if (end > extent) extent = end;
        }
    }
    if (!sr_inrange_n(t.addr, extent)) return GE_CAPTURE_TEXTURE_INVALID;
    const uint32_t physical = SR_PHYS(t.addr);
    const uint32_t end = physical + extent;
    if (physical >= SR_VRAM_CPU_BASE && end <= SR_VRAM_CPU_END)
        return GE_CAPTURE_TEXTURE_VRAM;
    if (physical < SR_VRAM_CPU_END && end > SR_VRAM_CPU_BASE)
        return GE_CAPTURE_TEXTURE_INVALID;
    return GE_CAPTURE_TEXTURE_SPARSE;
}

static int capture_texture_run(const TexLevel *t, const uint8_t *resident, uint32_t available,
                               uint32_t offset, uint32_t bytes) {
    return offset <= available && bytes <= available - offset &&
           (uint64_t)t->addr + offset + bytes <= UINT64_C(0x100000000) &&
           ge_capture_note_observed_sparse(t->addr + offset, resident + offset, bytes);
}

int ge_capture_note_texture_level(uint32_t level, const uint8_t *resident, uint32_t available) {
    const TexLevel t = tex_level_fetched(level);
    if (!g_ge_capture_active || !resident || !capture_texture_layout(&t, level)) return 0;
    const uint32_t width = (uint32_t)t.w, height = (uint32_t)t.h;
    const uint32_t stride = t.bufw ? t.bufw : width;
    if (ge.tex_fmt >= 8u) {
        for (uint32_t y = 0; y < height; y += 4u) {
            const uint32_t rows = height - y < 4u ? height - y : 4u;
            for (uint32_t x = 0; x < width; x += 4u) {
                const uint32_t offset = capture_dxt_offset(stride, x, y);
                /* The first four bytes hold one index row each. Endpoints and
                 * alpha bytes follow them, including in a partial block. */
                if (!capture_texture_run(&t, resident, available, offset, rows) ||
                    !capture_texture_run(&t, resident, available, offset + 4u,
                                         capture_dxt_bytes(rows) - 4u))
                    return 0;
            }
        }
        return 1;
    }
    const uint32_t bits = capture_tex_bits[ge.tex_fmt];
    /* Linear textures use one run per row. Swizzled tiles hold 16 row bytes.
     * Visit each active run so stride padding and partial tiles stay unfixed. */
    const uint32_t group = ge.tex_swizzle ? 128u / bits : width;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x += group) {
            const uint32_t count = width - x < group ? width - x : group;
            if (!capture_texture_run(&t, resident, available, texel_offset(stride, x, y, bits),
                                     (count * bits + 7u) / 8u))
                return 0;
        }
    }
    return 1;
}
#endif

/* Host bytes of the level a GPU decode is reading (tex_decode_host_begin), else NULL. */
static const uint8_t *s_tex_host;
static uint32_t s_tex_host_addr;

static inline uint32_t tex_r8(uint32_t a) {
    return s_tex_host ? s_tex_host[a - s_tex_host_addr] : MEM_R8(a);
}
static inline uint32_t tex_r16(uint32_t a) {
    if (s_tex_host) { uint16_t v; memcpy(&v, s_tex_host + (a - s_tex_host_addr), sizeof v); return v; }
    return MEM_R16(a);
}
static inline uint32_t tex_r32(uint32_t a) {
    if (s_tex_host) { uint32_t v; memcpy(&v, s_tex_host + (a - s_tex_host_addr), sizeof v); return v; }
    return MEM_R32(a);
}

/* Read a whole decoded level through one host pointer when every byte texel_offset can
 * address for it lies in one span ge_read_span accepts. Block-compressed formats keep the
 * scalar path. */
static void tex_decode_host_begin(const TexLevel *t) {
    static const uint8_t bits_of[8] = {16, 16, 16, 32, 4, 8, 16, 32};
    s_tex_host = NULL;
    if (ge.tex_fmt > 7u || t->w <= 0 || t->h <= 0) return;
    const uint32_t bits = bits_of[ge.tex_fmt];
    const uint32_t pitch = t->bufw ? t->bufw : (uint32_t)t->w;
    const uint32_t u = (uint32_t)t->w - 1u, v = (uint32_t)t->h - 1u;
    uint64_t last;
    if (!ge.tex_swizzle) {
        last = (uint64_t)v * ge_tex_row_bytes(pitch, bits) + ((u * bits) >> 3);
    } else {
        /* texel_offset's tile index grows with each of its terms; take each at its maximum. */
        const uint32_t tile_u = u / (32u / bits);
        last = 4ull * (7u * 4u + (uint64_t)(v / 8u) * ((pitch * bits / 32u) * 8u) + (tile_u % 4u) +
                       (uint64_t)(tile_u / 4u) * 32u) + 3u;
    }
    if (last + 4u > 0x00200000u) return;
    const uint8_t *host = ge_read_span(t->addr, (uint32_t)last + 4u);
    if (host) { s_tex_host = host; s_tex_host_addr = t->addr; }
}
static void tex_decode_host_end(void) { s_tex_host = NULL; }

/* A CLUT4/CLUT8 level read through the host pointer: each palette entry is expanded once
 * by clut_lookup, then every texel is its entry, at the address texel_offset gives the
 * per-texel sampler. tex_coord leaves an in-range coordinate of a power-of-two level as it
 * is, so the texels are the sampler's. Returns 0 when the per-texel path must run. */
static int tex_decode_clut_fast(const TexLevel *t, uint32_t *out) {
    if (!s_tex_host || (ge.tex_fmt != 4u && ge.tex_fmt != 5u) || s_stat_on > 0) return 0;
    if (t->w <= 0 || t->h <= 0 || t->w > 512 || t->h > 512 ||
        (t->w & (t->w - 1)) || (t->h & (t->h - 1)))
        return 0;
    const uint32_t entries = ge.tex_fmt == 5u ? 256u : 16u;
    uint32_t pal[256];
    uint8_t lit[256];
    for (uint32_t i = 0; i < entries; i++) {
        int r, g, b, a;
        clut_lookup(i, t->level, &r, &g, &b, &a);
        pal[i] = (uint32_t)(r & 0xFF) | ((uint32_t)(g & 0xFF) << 8) |
                 ((uint32_t)(b & 0xFF) << 16) | ((uint32_t)(a & 0xFF) << 24);
        lit[i] = (r | g | b) != 0;
    }
    const uint32_t stride = t->bufw ? t->bufw : (uint32_t)t->w;
    const uint32_t bits = ge.tex_fmt == 5u ? 8u : 4u;
    unsigned long nonzero = 0;
    for (uint32_t v = 0; v < (uint32_t)t->h; v++) {
        uint32_t *row = out + v * (uint32_t)t->w;
        for (uint32_t u = 0; u < (uint32_t)t->w; u++) {
            const uint8_t byte = s_tex_host[t->addr + texel_offset(stride, u, v, bits) - s_tex_host_addr];
            const uint32_t idx = bits == 8u ? byte : ((u & 1u) ? (uint32_t)(byte >> 4) : (uint32_t)(byte & 0xFu));
            row[u] = pal[idx];
            nonzero += lit[idx];
        }
    }
    g_tex_samples += (unsigned long)t->w * (unsigned long)t->h;
    g_tex_nonzero += nonzero;
    return 1;
}

static void sample_tex_level(const TexLevel *t, int tu, int tv, int *r, int *g, int *b, int *a) {
    g_tex_samples++;
    if (t->w > 0) {
        tu = tex_coord(tu, t->w, ge.tex_wrap & 1);
        tv = tex_coord(tv, t->h, (ge.tex_wrap >> 8) & 1);
    }
    uint32_t stride = t->bufw ? t->bufw : (uint32_t)t->w;
    uint32_t u = (uint32_t)tu, v = (uint32_t)tv;
    switch (ge.tex_fmt) {
        case 0: case 1: case 2:
            unpack_color(tex_r16(t->addr + texel_offset(stride, u, v, 16)), ge.tex_fmt, r, g, b, a); break;
        case 3:
            unpack_color(tex_r32(t->addr + texel_offset(stride, u, v, 32)), 3, r, g, b, a); break;
        case 4: {
            uint32_t off = texel_offset(stride, u, v, 4);
            uint8_t byte = (uint8_t)tex_r8(t->addr + off);
            int ni = (u & 1) ? (byte >> 4) : (byte & 0xF);
            clut_lookup((uint32_t)ni, t->level, r, g, b, a); break;
        }
        case 5: clut_lookup(tex_r8(t->addr + texel_offset(stride, u, v, 8)), t->level, r, g, b, a); break;
        case 6:  /* CLUT16: 16-bit index through the same shift/mask/start transform */
            clut_lookup(tex_r16(t->addr + texel_offset(stride, u, v, 16)), t->level, r, g, b, a); break;
        case 7:  /* CLUT32 */
            clut_lookup(tex_r32(t->addr + texel_offset(stride, u, v, 32)), t->level, r, g, b, a); break;
        case 8: case 9: case 10:
            sample_dxt(t->addr, stride, u, v, r, g, b, a); break;
        default: *r=*g=*b=*a=255; break;
    }
    if (*r | *g | *b) g_tex_nonzero++;
    if (s_stat_on > 0 && *a == 0) s_stat.texa0++;
}

static void sample_tex(int tu, int tv, int *r, int *g, int *b, int *a) {
    TexLevel t = tex_level(0u);
    sample_tex_level(&t, tu, tv, r, g, b, a);
}

/* Squared texel footprint of one pixel step: the larger squared length of the level-0
 * texel coordinate's x and y screen derivatives. Above 1 the texture is minified. */
static float tex_footprint_rho2(float du_dx, float dv_dx, float du_dy, float dv_dy) {
    float dx2 = du_dx * du_dx + dv_dx * dv_dx;
    float dy2 = du_dy * du_dy + dv_dy * dv_dy;
    return fmaxf(dx2, dy2);
}

/* Texture level of detail of one fragment (#1373) in 1/16 levels, before ge_tex_level_pick
 * (ge_shared.h) clamps it and picks the level and blend. Measured on a PSP-3000
 * (PSP-GE-MIP-001, docs/HARDWARE_ORACLE.md), every logarithm being ge_lod_log16's:
 *   constant (1, and the unused 3):  the TEXLEVEL bias (signed 4.4), whatever the footprint;
 *   automatic (0):  log16(rho) + bias, rho the footprint in level-0 texels per pixel, the larger
 *                   axis (a-u4, a-v4, al-u3v2);
 *   slope (2):      16 + log16(TEXLODSLOPE) - log16(q) + bias, q the fragment's 1/w (1 in
 *                   through mode): one level above the slope at w = 1 (s-s1-w1), one more per
 *                   doubling of w (s-s1-w2 .. s-s1-w8), and the texture size plays no part
 *                   (s-s1-w2-4x). log16(1/3) = -27 gives w = 3 level 2 + 11/16 (s-s1-w3).
 * `auto16` is the automatic mode's value before the bias; the caller computes it, since a
 * triangle's differs from a sprite's or a line's (raster_tri_lod_span).
 * Where w varies across a triangle (a-quad-w1to4, s-s1-w1to8) a triangle's fragment takes q,
 * in both modes, from its span's reference pixel (raster_tri_lod_span). */
static int tex_detail16(int auto16, float q) {
    int bias16 = (int)(ge.tex_lod_bias * 16.0f);
    switch (ge.tex_level_mode) {
    case 0u: return auto16 + bias16;
    case 2u: return 16 + ge_lod_log16(ge.tex_lod_slope) - ge_lod_log16(q) + bias16;
    default: return bias16;
    }
}

/* #3407, inspired by the Persona Switch port. These tables live for one
 * software triangle or sprite. Only the offsets and palette are cached.
 * Reading the index at each tap keeps writes to an overlapping target visible. */
static struct {
    const uint8_t *bytes;
    uint32_t row[GE_TEX_FETCH_MAX], col[GE_TEX_FETCH_MAX], palette[256];
    int all_lit;
} s_draw_tex;

/* Selftest bits for palette, direct writes, clear, strip and one tap. */
static int s_2d_disabled;
static unsigned s_2d_paths;

/* Selftest A/B. Report which shortcuts ran since the last call. */
unsigned ge_test_2d_paths(int disable) {
    unsigned paths = s_2d_paths;
    s_2d_paths = 0;
    s_2d_disabled = disable;
    return paths;
}

static void draw_texture_begin(int pixels, int strip) {
    if (s_2d_disabled || pixels < 1024 || !ge.tex_enable || ge.clear || ge_tex_mip_active(&ge) ||
        (!strip && ge.tex_fmt != 4 && ge.tex_fmt != 5)) return;
    TexLevel t = tex_level_fetched(0);
    if (t.w <= 0 || t.h <= 0 || t.w > GE_TEX_FETCH_MAX || t.h > GE_TEX_FETCH_MAX ||
        t.bufw > 0xFFFFu) return;
    const unsigned bits = strip ? 32 : ge.tex_fmt == 4 ? 4 : 8;
    /* texel_offset is the sum of its two axes, even when swizzled.
     * A narrow swizzled pitch can step backwards at a tile boundary. */
    uint32_t last = 0;
    for (int y = 0; y < t.h; y++) {
        uint32_t row = texel_offset(t.bufw, 0, y, bits);
        s_draw_tex.row[y] = row;
        if (row > last) last = row;
    }
    for (int x = 0; x < t.w; x++) s_draw_tex.col[x] = texel_offset(t.bufw, x, 0, bits);
    /* Columns never decrease. The pitch check bounds the sum below 128 MiB. */
    s_draw_tex.bytes = ge_ram_span(t.addr, last + s_draw_tex.col[t.w - 1] + (strip ? 4u : 1u));
    if (!s_draw_tex.bytes) return;
    s_draw_tex.all_lit = !strip && s_stat_on <= 0;
    if (strip) {
        s_2d_paths |= 8;
        return;
    }
    for (unsigned i = 0; i < (1u << bits); i++) {
        int r, g, b, a;
        clut_lookup(i, 0, &r, &g, &b, &a);
        if (!(r | g | b)) s_draw_tex.all_lit = 0;
        s_draw_tex.palette[i] = r | (g << 8) | (b << 16) | ((uint32_t)a << 24);
    }
    s_2d_paths |= 1;
}

static inline uint32_t draw_tap(int x, int y) {
    const int u = tex_coord(x, ge.tex_w, ge.tex_wrap & 1);
    const int v = tex_coord(y, ge.tex_h, ge.tex_wrap & 0x100);
    const unsigned off = s_draw_tex.row[v] + s_draw_tex.col[u];
    uint32_t c;
    if (ge.tex_fmt == 3) memcpy(&c, s_draw_tex.bytes + off, 4);
    else {
        unsigned i = s_draw_tex.bytes[off];
        if (ge.tex_fmt == 4) i = (i >> (4 * (u & 1))) & 15;
        c = s_draw_tex.palette[i];
    }
    g_tex_samples++;
    g_tex_nonzero += (c & 0xFFFFFFu) != 0;
    if (s_stat_on > 0 && !(c >> 24)) s_stat.texa0++;
    return c;
}

/* Two independent 12-bit sums per word. Truncate after each axis
 * just like ge_bilinear_mix (PSP-GE-EXACT-006). */
static inline uint32_t draw_mix(uint32_t a, uint32_t b, unsigned f) {
    const uint32_t m = 0x00FF00FFu;
    uint32_t rb = (a & m) * (16 - f) + (b & m) * f;
    uint32_t ga = ((a >> 8) & m) * (16 - f) + ((b >> 8) & m) * f;
    return ((rb >> 4) & m) | (((ga >> 4) & m) << 8);
}

/* Filter one level at level-0 texel coordinates. The rule is measured on a PSP-3000
 * (PSP-GE-SAMPLE-001, issue #282; docs/HARDWARE_ORACLE.md) for through-mode triangles and
 * sprites at level 0: a pixel samples the coordinate interpolated at its centre, texel i
 * covers [i, i + 1) so its centre is i + 0.5, nearest returns texel floor(s), and bilinear
 * takes taps floor(s - 0.5) and the next texel with the second tap's weight frac(s - 0.5)
 * truncated to 1/16; each channel is mixed and truncated along the row first, then between the two
 * rows (ge_bilinear_mix, PSP-GE-EXACT-006). Callers pass the coordinate at the pixel centre.
 *
 * Every level spans the same normalised texture, so with that rule the level-0 coordinate
 * fu is fu * wL / w0 in level L (the GL/Vulkan normalised-coordinate rule the Vulkan
 * backend samples its mip chain with). Levels above 0 are unmeasured on a PSP. */
static void sample_level_f(uint32_t level, float fu, float fv_coord, int use_linear,
                           int *r, int *g, int *b, int *a) {
    TexLevel t = tex_level(level);
    if (level != 0u && ge.tex_w > 0 && ge.tex_h > 0) {
        fu *= (float)t.w / (float)ge.tex_w;
        fv_coord *= (float)t.h / (float)ge.tex_h;
    }
    if (!use_linear) {
        if (s_draw_tex.bytes) {
            unpack_color(draw_tap((int)floorf(fu), (int)floorf(fv_coord)), 3, r, g, b, a);
            return;
        }
        sample_tex_level(&t, (int)floorf(fu), (int)floorf(fv_coord), r, g, b, a);
        return;
    }
    float su = fu - 0.5f, sv = fv_coord - 0.5f;
    int u0 = (int)floorf(su), v0 = (int)floorf(sv);
    int fx = (int)((su - (float)u0) * 16.0f), fy = (int)((sv - (float)v0) * 16.0f);
    if (fx < 0) fx = 0;
    if (fx > 15) fx = 15;
    if (fy < 0) fy = 0;
    if (fy > 15) fy = 15;
    if (s_draw_tex.bytes) {
        /* A zero weight still counts as a tap. Skip its load only when
         * the palette proves the nonblack count without reading the index. */
        uint32_t p = draw_tap(u0, v0);
        if (!(fx | fy) && s_draw_tex.all_lit) {
            g_tex_samples += 3;
            g_tex_nonzero += 3;
            s_2d_paths |= 16;
            unpack_color(p, 3, r, g, b, a);
            return;
        }
        uint32_t q = draw_tap(u0 + 1, v0);
        uint32_t s = draw_tap(u0, v0 + 1), t1 = draw_tap(u0 + 1, v0 + 1);
        if (fx | fy) p = draw_mix(draw_mix(p, q, fx), draw_mix(s, t1, fx), fy);
        unpack_color(p, 3, r, g, b, a);
        return;
    }
    int r0,g0,b0,a0, r1,g1,b1,a1, r2,g2,b2,a2, r3,g3,b3,a3;
    sample_tex_level(&t, u0,   v0,   &r0,&g0,&b0,&a0);
    sample_tex_level(&t, u0+1, v0,   &r1,&g1,&b1,&a1);
    sample_tex_level(&t, u0,   v0+1, &r2,&g2,&b2,&a2);
    sample_tex_level(&t, u0+1, v0+1, &r3,&g3,&b3,&a3);
    *r = ge_bilinear_mix(r0, r1, r2, r3, fx, fy);
    *g = ge_bilinear_mix(g0, g1, g2, g3, fx, fy);
    *b = ge_bilinear_mix(b0, b1, b2, b3, fx, fy);
    *a = ge_bilinear_mix(a0, a1, a2, a3, fx, fy);
}

/* Sample at level-0 texel coordinates. `minifying` picks TEXFILTER's minification or
 * magnification field for filtering within a level (shade() decides it: the footprint test
 * with mip levels off, the level of detail with them on); `level` and `frac` are
 * ge_tex_level_pick's. A blend weighs each channel of the two levels by 16 - frac and frac
 * and truncates the sum's sixteenth (PSP-GE-MIP-001 cl-b0f1: green 255 at 15/16 is 239). That cell reads
 * flat levels: that each level is filtered and truncated by itself before the blend is not measured. */
static void sample_tex_f(float fu, float fv_coord, int minifying, uint32_t level, int frac,
                         int *r, int *g, int *b, int *a) {
    static int nobil = -1; if (nobil < 0) nobil = getenv("SR_NOBILINEAR") ? 1 : 0;
    int filter_linear = minifying ? (ge.tex_filter & 1) : ((ge.tex_filter >> 8) & 1);
    int use_linear = !nobil && filter_linear;
    sample_level_f(level, fu, fv_coord, use_linear, r, g, b, a);
    if (frac <= 0) return;
    int r1, g1, b1, a1;
    sample_level_f(level + 1u, fu, fv_coord, use_linear, &r1, &g1, &b1, &a1);
    *r = (*r * (16 - frac) + r1 * frac) >> 4; *g = (*g * (16 - frac) + g1 * frac) >> 4;
    *b = (*b * (16 - frac) + b1 * frac) >> 4; *a = (*a * (16 - frac) + a1 * frac) >> 4;
}

/* SR_TEXDUMP=1: write each distinct texture used by a draw once per run as
 * tex_ADDR_fF_WxH.ppm (and alpha as a grayscale _a.pgm), decoded through the EXACT
 * sampler path the rasterizer uses (swizzle + CLUT included). Separates "texture decodes
 * wrong" from "UV/lighting wrong" without guessing. */
static void texdump_maybe(void) {
    static int on = -1;
    static uint32_t after = 0;
    if (on < 0) {
        on = getenv("SR_TEXDUMP") ? 1 : 0;
        const char *after_text = getenv("SR_TEXDUMP_AFTER");
        if (after_text && after_text[0]) {
            unsigned long value = strtoul(after_text, NULL, 10);
            if (value <= UINT32_MAX) after = (uint32_t)value;
        }
    }
    if (!on || s_ge_frame < after || !ge.tex_enable || !ge.tex_addr) return;
    static uint32_t seen[32]; static int n = 0;
    for (int i = 0; i < n; i++) if (seen[i] == ge.tex_addr) return;
    if (n >= 32) return;
    seen[n++] = ge.tex_addr;
    int w = (int)ge.tex_w, h = (int)ge.tex_h;
    if (w <= 0 || h <= 0 || w > 512 || h > 512) return;
    char path[160];
    snprintf(path, sizeof(path), "tex_%08" PRIx32 "_f%" PRIu32 "_%dx%d.ppm", ge.tex_addr, ge.tex_fmt, w, h);
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    char patha[160];
    snprintf(patha, sizeof(patha), "tex_%08" PRIx32 "_f%" PRIu32 "_%dx%d_a.pgm", ge.tex_addr, ge.tex_fmt, w, h);
    FILE *fa = fopen(patha, "wb");
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    if (fa) fprintf(fa, "P5\n%d %d\n255\n", w, h);
    for (int v = 0; v < h; v++)
        for (int u = 0; u < w; u++) {
            int r, g, b, a;
            sample_tex(u, v, &r, &g, &b, &a);
            unsigned char px[3] = { (unsigned char)r, (unsigned char)g, (unsigned char)b };
            fwrite(px, 1, 3, fp);
            if (fa) { unsigned char pa = (unsigned char)a; fwrite(&pa, 1, 1, fa); }
        }
    fclose(fp);
    if (fa) fclose(fa);
    fprintf(stderr, "TEXDUMP f=%" PRIu32 " wrote %s clut=0x%08" PRIx32 "/0x%08" PRIx32 " sw=%d bufw=%" PRIu32 " filter=0x%03" PRIx32 "\n",
            s_ge_frame, path, ge.clut_addr, ge.clut_fmt, ge.tex_swizzle, ge.tex_bufw, ge.tex_filter);
}

/* One texel of a linear direct-colour row (PSM 0-3) as r|g<<8|b<<16|a<<24, by the same
 * unpack_color expansion the sampler uses. `row` holds the row's bytes as stored. */
static uint32_t ge_direct_texel(const uint8_t *row, uint32_t x, uint32_t psm) {
    int r, g, b, a;
    if (psm == 3) {
        uint32_t texel;
        memcpy(&texel, row + (size_t)x * 4u, 4u);
        return texel;
    }
    uint16_t texel;
    memcpy(&texel, row + (size_t)x * 2u, 2u);
    unpack_color(texel, (int)psm, &r, &g, &b, &a);
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

/* ge_direct_texel for the first `w` texels of a row, with the format chosen once per row:
 * the same expansion unpack_color does for each texel. */
static void ge_direct_row(uint32_t *restrict dst, const uint8_t *restrict row, int w, uint32_t psm) {
    if (psm == 3u) { memcpy(dst, row, (size_t)w * 4u); return; }
    /* One branch-free loop per format, so the compiler can expand several texels at once. */
    if (psm == 0u) {
        for (int x = 0; x < w; x++) {
            uint16_t t16;
            memcpy(&t16, row + (size_t)x * 2u, 2u);
            const uint32_t t = t16;
            uint32_t r = t & 0x1Fu, g = (t >> 5) & 0x3Fu, b = (t >> 11) & 0x1Fu;
            r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
            dst[x] = r | (g << 8) | (b << 16) | 0xFF000000u;
        }
    } else if (psm == 1u) {
        for (int x = 0; x < w; x++) {
            uint16_t t16;
            memcpy(&t16, row + (size_t)x * 2u, 2u);
            const uint32_t t = t16;
            uint32_t r = t & 0x1Fu, g = (t >> 5) & 0x1Fu, b = (t >> 10) & 0x1Fu;
            r = (r << 3) | (r >> 2); g = (g << 3) | (g >> 2); b = (b << 3) | (b >> 2);
            dst[x] = r | (g << 8) | (b << 16) | ((t >> 15) * 0xFF000000u);
        }
    } else {
        for (int x = 0; x < w; x++) {
            uint16_t t16;
            memcpy(&t16, row + (size_t)x * 2u, 2u);
            const uint32_t t = t16;
            dst[x] = ((t & 0xFu) | ((t & 0xF0u) << 4) | ((t & 0xF00u) << 8) | ((t & 0xF000u) << 12)) * 17u;
        }
    }
}

/* A DEPTH16 value as the VRAMDUMP decoder shows it: its high byte as opaque grey. */
static uint32_t ge_depth16_gray(uint16_t z) {
    uint32_t gray = (uint32_t)(z >> 8);
    return gray | (gray << 8) | (gray << 16) | 0xFF000000u;
}

/* All views name the same depth window. Outside VRAM read the address as given. */
static uint32_t ge_depth16_pixel_address(uint32_t linear, int depth_8888) {
    uint32_t phys = SR_PHYS(linear);
    if (phys < 0x00200000u) phys += SR_VRAM_CPU_BASE;
    if (!sr_vram_cpu_aperture(phys)) return linear;
    return ge_zbuf_guest_address(SR_VRAM_CPU_BASE | (phys & 0x001FFFFFu), depth_8888);
}

int ge_vram_decode_surface(uint32_t addr, uint32_t width, uint32_t height, uint32_t stride,
                           uint32_t format, uint32_t *out) {
    uint8_t row[GE_VRAM_VIEW_MAX_WIDTH * 4u];
    SrGuestRectSpan source;
    uint32_t bpp = format == 3u ? 4u : 2u;
    if (!out || !width || !height || width > GE_VRAM_VIEW_MAX_WIDTH ||
        height > GE_VRAM_VIEW_MAX_HEIGHT || stride < width || (format > 3u && format != 11u))
        return 0;
    /* The whole rectangle first: nothing is read unless every row is readable now. */
    if (!sr_guest_rect_readable(addr, 0u, 0u, stride, width, height, bpp, &source) ||
        !sr_guest_span_readable_current(source.first, source.total_bytes))
        return 0;
    if (format == 11u) {
        /* Depth is read pixel by pixel where the GE stored it (ge_depth16_pixel_address), so
         * every address those reads reach is checked readable now, the same way. */
        uint32_t span_first = source.first, span_bytes = source.total_bytes;
        uint32_t phys = SR_PHYS(source.first);
        if (phys < 0x00200000u) phys += SR_VRAM_CPU_BASE;
        if (sr_vram_cpu_aperture(phys)) {
            const uint64_t lo = SR_VRAM_CPU_BASE | (phys & 0x001FFFFFu);
            const uint64_t hi = lo + source.total_bytes - 1u;
            uint64_t min_addr, max_addr;
            if (hi >= SR_VRAM_CPU_BASE + 0x00200000u) return 0;   /* runs past the 2 MiB */
            ge_zbuf_range_extremes(lo, hi, ge.fbfmt == 3u, &min_addr, &max_addr);
            span_first = (uint32_t)min_addr;
            span_bytes = (uint32_t)(max_addr - min_addr + 1u);
        }
        if (!sr_guest_span_readable_current(span_first, span_bytes)) return 0;
        for (uint32_t y = 0; y < height; y++) {
            uint32_t *dst = out + (size_t)y * width;
            for (uint32_t x = 0; x < width; x++) {
                uint16_t z;
                if (!sr_guest_copy_in(&z, ge_depth16_pixel_address(
                                              source.first + y * source.row_pitch + x * 2u, ge.fbfmt == 3u), 2u))
                    return 0;
                dst[x] = ge_depth16_gray(z);
            }
        }
        return 1;
    }
    for (uint32_t y = 0; y < height; y++) {
        uint32_t *dst = out + (size_t)y * width;
        if (!sr_guest_copy_in(row, source.first + y * source.row_pitch, source.row_bytes))
            return 0;
        for (uint32_t x = 0; x < width; x++) dst[x] = ge_direct_texel(row, x, format);
    }
    return 1;
}

/* GPU backend texture decode: current texture, through the exact sampler path above.
 * Linear (non-swizzled) direct-color formats take a row-wise fast path with the same
 * unpack_color expansion — render-to-texture sources are re-decoded every frame and the
 * per-texel sample_tex call (wrap + swizzle offset math) dominates otherwise. */
void ge_decode_tex_rgba(uint32_t *out) {
    const TexLevel level0 = tex_level_fetched(0u);
    const int w = level0.w, h = level0.h;
    if (!ge.tex_swizzle && ge.tex_fmt <= 3) {
        uint32_t bpp = ge.tex_fmt == 3 ? 4u : 2u;
        /* Rows are whole 16-byte lines, as the sampler reads them (ge_tex_row_bytes). */
        uint32_t stride = ge_tex_row_bytes(level0.bufw, bpp * 8u) / bpp;
        SrGuestRectSpan source;
        /* A texture given through the 0x042 or 0x046 VRAM mirror (#1049: a movie drawn as a
         * texture) is not host-contiguous, so no host pointer can cover it. Each row is read
         * with sr_guest_copy_in(), which translates it piece by piece the way texel loads
         * through that view do. Only a rectangle that leaves the arena decodes to zero. */
        if (w > 0 && h > 0 && w <= 512 &&
            sr_guest_rect_geometry(ge.tex_addr, 0u, 0u, stride, (uint32_t)w,
                                   (uint32_t)h, bpp, &source) &&
            sr_inrange_n(source.first, source.total_bytes) &&
            sr_guest_span_hits_swizzled_vram_mirror(source.first, source.total_bytes)) {
            uint8_t row[512u * 4u];
            for (int v = 0; v < h; v++) {
                uint32_t *dst = out + (uint32_t)v * (uint32_t)w;
                (void)sr_guest_copy_in(row, source.first + (uint32_t)v * source.row_pitch,
                                       source.row_bytes);
                ge_direct_row(dst, row, w, ge.tex_fmt);
            }
            return;
        }
        if (w <= 0 || h <= 0 ||
            !sr_guest_rect_readable(ge.tex_addr, 0u, 0u, stride,
                                    (uint32_t)w, (uint32_t)h,
                                    bpp, &source) ||
            !sr_guest_span_readable_current(source.first, source.total_bytes)) {
            if (w > 0 && h > 0)
                memset(out, 0, (size_t)w * (size_t)h * 4u);
            return;
        }
        /* The rows are read through a host pointer, so the capture is told here, as the
         * scalar accessors tell it (ge_capture.h): the replay has only the pages it noted. */
        if (g_ge_capture_active) ge_capture_note_memory(source.first, source.total_bytes);
        for (int v = 0; v < h; v++) {
            uint32_t *dst = out + (uint32_t)v * (uint32_t)w;
            ge_direct_row(dst, (const uint8_t *)SR_HOST(source.first + (uint32_t)v * source.row_pitch),
                          w, ge.tex_fmt);
        }
        return;
    }
    tex_decode_host_begin(&level0);
    if (tex_decode_clut_fast(&level0, out)) { tex_decode_host_end(); return; }
    for (int v = 0; v < h; v++)
        for (int u = 0; u < w; u++) {
            int r, g, b, a;
            sample_tex(u, v, &r, &g, &b, &a);
            out[v * w + u] = (uint32_t)(r & 0xFF) | ((uint32_t)(g & 0xFF) << 8) |
                                    ((uint32_t)(b & 0xFF) << 16) | ((uint32_t)(a & 0xFF) << 24);
        }
    tex_decode_host_end();
}

/* GPU backend mip decode (#1373): one level through the per-level sampler path the
 * software rasterizer uses (sample_level_f), so format, swizzle and CLUT match level 0. */
void ge_decode_tex_level_rgba(uint32_t level, uint32_t *out) {
    TexLevel t = tex_level_fetched(level);
    tex_decode_host_begin(&t);
    if (tex_decode_clut_fast(&t, out)) { tex_decode_host_end(); return; }
    for (int v = 0; v < t.h; v++)
        for (int u = 0; u < t.w; u++) {
            int r, g, b, a;
            sample_tex_level(&t, u, v, &r, &g, &b, &a);
            out[v * t.w + u] = (uint32_t)(r & 0xFF) | ((uint32_t)(g & 0xFF) << 8) |
                               ((uint32_t)(b & 0xFF) << 16) | ((uint32_t)(a & 0xFF) << 24);
        }
    tex_decode_host_end();
}

static uint16_t pack565(int r, int g, int b)           { return (uint16_t)(((r>>3)&0x1F)|(((g>>2)&0x3F)<<5)|(((b>>3)&0x1F)<<11)); }
static uint16_t pack5551(int r, int g, int b, int a)   { return (uint16_t)(((r>>3)&0x1F)|(((g>>3)&0x1F)<<5)|(((b>>3)&0x1F)<<10)|(a>=128?0x8000:0)); }
static uint16_t pack4444(int r, int g, int b, int a)   { return (uint16_t)(((r>>4)&0xF)|(((g>>4)&0xF)<<4)|(((b>>4)&0xF)<<8)|(((a>>4)&0xF)<<12)); }
static uint32_t pack8888(int r, int g, int b, int a)   { return (uint32_t)(r&0xFF)|((uint32_t)(g&0xFF)<<8)|((uint32_t)(b&0xFF)<<16)|((uint32_t)(a&0xFF)<<24); }
static uint32_t pack_fb(int r, int g, int b, int a) {
    switch (ge.fbfmt & 3) {
        case 1: return pack5551(r,g,b,a);
        case 2: return pack4444(r,g,b,a);
        case 3: return pack8888(r,g,b,a);
        default: return pack565(r,g,b);
    }
}

static uint32_t ge_rel_addr(uint32_t data) {
    uint32_t base_ext = ((ge.base & 0x000F0000u) << 8) | (data & 0x00FFFFFFu);
    return (ge.offset + base_ext) & 0x0FFFFFFFu;
}

/* PSP VRAM is 2 MiB at 0x04000000, mirrored across the whole 0x04xxxxxx window: the
 * 20-bit fold below reproduces the hardware mirror, it is not a truncation.  Color
 * buffers may also legally be placed in main RAM (render-to-RAM); those addresses pass
 * through untouched instead of being folded into the VRAM window (MEM_* validates the
 * range at access time). */
static inline int ge_is_vram_view(uint32_t addr) {
    return addr < 0x00200000u || (addr & 0x0F000000u) == 0x04000000u;
}
static inline uint32_t ge_vram_fold(uint32_t addr) { return 0x04000000u | (addr & 0x001FFFFFu); }

/* A draw target's address: a VRAM view folded as above, any other address masked to 28 bits.
 * ge_fb_addr and the widescreen slots (ge_wide_norm) share it. */
static inline uint32_t ge_target_addr(uint32_t addr) {
    return ge_is_vram_view(addr) ? ge_vram_fold(addr) : (addr & 0x0FFFFFFFu);
}

static uint32_t ge_fb_addr(void) {
    /* HST emits VRAM display targets as 2 MiB-local GE offsets (0 / 0x44000).
     * Preserve explicit main-RAM targets, but fold local offsets into the PSP
     * eDRAM window. Without this, software GE overwrites low recompiled code and
     * the Vulkan backend rejects every target as non-VRAM. */
    return ge_target_addr(ge.fbp);
}

uint32_t ge_fb_addr_of(const GeState *state) {
    return state ? ge_target_addr(state->fbp) : 0u;
}

static uint32_t ge_normalize_vram_target(uint32_t addr) {
    return addr < 0x00200000u ? (0x04000000u | addr) : addr;
}

unsigned long g_ge_pixels = 0;
static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static float clampf01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

/* The colour target's own pixel loads and stores. The guest-memory accessors run the CPU
 * view's work on every VRAM access: per-byte mirror translation, the store watches and the
 * depth/renderer coherence hooks. For a depth-tested, blended pixel that was about 3000
 * host cycles, enough that a full-screen sprite each frame left a low-priority loading
 * thread almost no time. A pixel in the linear VRAM view (0x040xxxxx, which maps one to
 * one) is read and written in place when that does exactly what the accessors would: no
 * renderer hooks or GE capture, no store watch armed, and not overlapping the live depth
 * surface (those accessors would write the software depth back first, or drop it). Every
 * other access keeps the accessor path. The in place path also reads the word at
 * 0x04084000 from VRAM: sr_r32 answers a CPU load there with a GE status value, which is
 * a CPU-side shim and was never meant to replace a pixel of a colour target at 0x04000000. */
static unsigned long long s_fb_direct_accesses, s_fb_accessor_accesses;

/* Whether the guest bytes [phys, phys + width) may be read and written in place, by the rule
 * above. One pixel asks for its own bytes. A direct draw asks once for its whole
 * rectangle, row padding included, which holds for every pixel inside it when it holds for
 * the span. The span is bounded before the subtraction, so no width can wrap it. */
static inline int ge_fb_direct_span(uint32_t phys, uint32_t width) {
#ifdef SR_GE_VRAM_DECODER_CLI
    (void)phys; (void)width;
    return 0;
#else
    const uint32_t vram_end = SR_VRAM_CPU_BASE + 0x00200000u;
    return !s_gpu && !g_ge_capture_active && !g_sr_mem_watch_count && !g_sr_store_context_pc &&
           !g_sr_last_writer_enabled && !g_sr_heap_watch && !SR_WATCH_ACTIVE() &&
           phys >= SR_VRAM_CPU_BASE && phys <= vram_end && width <= vram_end - phys &&
           !ge_zbuf_range_overlaps(phys, width);
#endif
}

static uint8_t *ge_fb_host(uint32_t addr, uint32_t width) {
#ifdef SR_GE_VRAM_DECODER_CLI
    (void)addr; (void)width;
    return NULL;
#else
    uint32_t phys = SR_PHYS(addr);
    if (!ge_fb_direct_span(phys, width)) return NULL;
    return SR_HOST_LINEAR(phys);
#endif
}

static uint8_t *ge_fb_pixel(uint32_t addr, uint32_t width) {
    uint8_t *p = ge_fb_host(addr, width);
    if (p) s_fb_direct_accesses++; else s_fb_accessor_accesses++;
    return p;
}

void ge_fb_access_counts(unsigned long long *direct, unsigned long long *accessor) {
    if (direct) *direct = s_fb_direct_accesses;
    if (accessor) *accessor = s_fb_accessor_accesses;
}

/* Do not let a row carry colour into a VRAM mirror. The PSP address there is unknown.
 * Render-to-RAM draws still use the guest accessors. */
static int ge_fb_past_vram(uint32_t addr, uint32_t bytes) {
    if (addr <= SR_VRAM_CPU_BASE + 0x00200000u - bytes || addr >= SR_RAM_BASE ||
        !ge_is_vram_view(ge.fbp)) return 0;
    static int reported;
    if (!reported) {
        reported = 1;
        fprintf(stderr, "SEMANTIC_BOUNDARY: VRAM_COLOUR_PAST_VRAM. Skipping colour beyond VRAM.\n");
    }
    return 1;
}

static uint32_t ge_fb_load(uint32_t addr, int is32) {
    uint8_t *host = ge_fb_pixel(addr, is32 ? 4u : 2u);
    if (host) {
        if (is32) { uint32_t v; memcpy(&v, host, 4); return v; }
        uint16_t v; memcpy(&v, host, 2); return v;
    }
    if (ge_fb_past_vram(addr, is32 ? 4u : 2u)) return 0;
    return is32 ? MEM_R32(addr) : MEM_R16(addr);
}

static void ge_fb_store(uint32_t addr, int is32, uint32_t value) {
    uint8_t *host = ge_fb_pixel(addr, is32 ? 4u : 2u);
    if (host) {
        if (is32) memcpy(host, &value, 4);
        else { uint16_t v = (uint16_t)value; memcpy(host, &v, 2); }
        return;
    }
    if (ge_fb_past_vram(addr, is32 ? 4u : 2u)) return;
    if (is32) MEM_W32(addr, value);
    else      MEM_W16(addr, (uint16_t)value);
}

static void read_fb_px(int x, int y, int *r, int *g, int *b, int *a) {
    if (__builtin_expect(s_wing != NULL, 0)) {
        unpack_color(s_wing->color[WING_PX(x, y)], ge.fbfmt & 3, r, g, b, a);
        if ((ge.fbfmt & 3) == 0) *a = 0;
        return;
    }
    uint32_t stride = ge.fbw ? ge.fbw : 512;
    uint32_t off = (uint32_t)(y*(int)stride + x);
    if ((ge.fbfmt & 3) == 3) unpack_color(ge_fb_load(ge_fb_addr() + off*4, 1), 3, r,g,b,a);
    else                     unpack_color(ge_fb_load(ge_fb_addr() + off*2, 0), ge.fbfmt&3, r,g,b,a);
    /* A 565 pixel's alpha, and so its stencil value, reads as 0 (PSP-GE-RASTER-001
     * st565-eq0, b565-da-ida). */
    if ((ge.fbfmt & 3) == 0) *a = 0;
}

/* One blend factor, 0..255 except the doubled alphas: 2a runs to 510 and 255 - 2a goes
 * negative, unclamped (PSP-GE-RASTER-001 b-2sa-2isa, b-2isa-2sa, b-2da-2ida). */
static int factor_component(int f, int chan, int sr, int sg, int sb, int sa, int dr, int dg, int db, int da, int srcSide) {
    int sv = chan==0?sr:(chan==1?sg:sb), dv = chan==0?dr:(chan==1?dg:db);
    int fixedA = chan==0?(ge.blend_fixa&0xFF):(chan==1?((ge.blend_fixa>>8)&0xFF):((ge.blend_fixa>>16)&0xFF));
    int fixedB = chan==0?(ge.blend_fixb&0xFF):(chan==1?((ge.blend_fixb>>8)&0xFF):((ge.blend_fixb>>16)&0xFF));
    switch (f & 0xF) {
        case 0: return srcSide?dv:sv;    case 1: return 255-(srcSide?dv:sv);
        case 2: return sa;               case 3: return 255-sa;
        case 4: return da;               case 5: return 255-da;
        case 6: return sa*2;             case 7: return 255-sa*2;
        case 8: return da*2;             case 9: return 255-da*2;
        case 10: default: return srcSide?fixedA:fixedB;
    }
}

/* A colour times a blend factor as the PSP rounds it: floor((2v + 1)(2|f| + 1) / 1024), each
 * product on its own before the equation, with the factor's sign applied afterwards (only
 * 255 - 2a can be negative). Exact for every pixel of the PSP-GE-RASTER-001 blend cells. */
static int blend_mul(int v, int f) {
    if (f < 0) return -(((2*v + 1) * (1 - 2*f)) >> 10);
    return ((2*v + 1) * (2*f + 1)) >> 10;
}

static int blend_chan(int s, int d, int sf, int df, int eq) {
    int sv=blend_mul(s,sf), dv=blend_mul(d,df);
    switch (eq&7) {
        case 1: return clamp8(sv-dv); case 2: return clamp8(dv-sv);
        /* min/max/absdiff ignore the blend factors on the PSP. */
        case 3: return s<d?s:d;       case 4: return s>d?s:d;
        case 5: return abs(s-d);
        /* Equations 6 and 7 pass the source colour through (PSP-GE-RASTER-001 b-eq6, b-eq7). */
        case 6: case 7: return s;
        case 0: default: return clamp8(sv+dv);
    }
}

/* The blend unit for one pixel: both factors from BLENDMODE (and the fixed colours) and the
 * equation, applied to the source colour against the destination. compose_px_rgba and the host
 * twin (ge_twin_compose) both call it, so the two cannot blend differently. */
static inline void ge_blend_rgb(int *r, int *g, int *b, int src_a, int dr, int dg, int db, int da) {
    const int eq = (int)((ge.blend_mode >> 8) & 7);
    const int fa = (int)(ge.blend_mode & 0xF), fb = (int)((ge.blend_mode >> 4) & 0xF);
    const int sr = *r, sg = *g, sb = *b;
    const int rfa = factor_component(fa, 0, sr, sg, sb, src_a, dr, dg, db, da, 1);
    const int gfa = factor_component(fa, 1, sr, sg, sb, src_a, dr, dg, db, da, 1);
    const int bfa = factor_component(fa, 2, sr, sg, sb, src_a, dr, dg, db, da, 1);
    const int rfb = factor_component(fb, 0, sr, sg, sb, src_a, dr, dg, db, da, 0);
    const int gfb = factor_component(fb, 1, sr, sg, sb, src_a, dr, dg, db, da, 0);
    const int bfb = factor_component(fb, 2, sr, sg, sb, src_a, dr, dg, db, da, 0);
    *r = blend_chan(sr, dr, rfa, rfb, eq);
    *g = blend_chan(sg, dg, gfa, gfb, eq);
    *b = blend_chan(sb, db, bfa, bfb, eq);
}

/* PSP-GE-RASTER-002: colour at (x, y) uses y * fbw + x, even past fbw. The scissor
 * clips it. Columns past 511 remain unmeasured here. Keep REGION1's own range (#5717). */
static inline int raster_columns(void) {
    return ge.region_start ? 1024 : 512;
}

static int pixel_in_bounds(int x, int y) {
    /* A wing pass replaces the screen's columns and the scissor's (which spans the screen:
     * wide_target) with the pass's canvas columns; the scissor's rows still apply. */
    if (__builtin_expect(s_wing != NULL, 0))
        return x >= s_wing_x0 && x <= s_wing_x1 && y >= 0 && y < 272 &&
               y >= ge.scis_y1 && y <= ge.scis_y2;
    return x >= 0 && x < raster_columns() && y >= 0 && y < 272 &&
           x >= ge.scis_x1 && x <= ge.scis_x2 && y >= ge.scis_y1 && y <= ge.scis_y2;
}

/* The pixels pixel_in_bounds() accepts, as one rectangle with inclusive bounds; empty when x1 < x0
 * or y1 < y0. A loop that visits only these pixels writes what a loop over the whole primitive
 * writes, because every other pixel is refused before it is read or written (#3407, path 5). */
static void pixel_bounds_rect(int *x0, int *y0, int *x1, int *y1) {
    if (__builtin_expect(s_wing != NULL, 0)) {
        *x0 = s_wing_x0;
        *x1 = s_wing_x1;
    } else {
        int columns = raster_columns() - 1;
        *x0 = ge.scis_x1 > 0 ? ge.scis_x1 : 0;
        *x1 = ge.scis_x2 < columns ? ge.scis_x2 : columns;
    }
    *y0 = ge.scis_y1 > 0 ? ge.scis_y1 : 0;
    *y1 = ge.scis_y2 < 271 ? ge.scis_y2 : 271;
}

/* Sprite pixels whose colour was computed (selftest only: the scissor clamp of #3407). */
static uint64_t s_sprite_shaded_px;
uint64_t ge_sprite_selftest_shaded_pixels(void) { return s_sprite_shaded_px; }

/* A drawing region that does not start at 0 (REGION1, #5717; PSP-GE-REGION-001). Nothing is drawn above or left of
 * its start. Every other pixel, and its depth, lands as many rows further up and columns further left, the columns
 * rounded up to a multiple of 4; an odd start also mirrors each group of four. A column left of 0 becomes 1023 and
 * down: the pixel's place is still its row times the buffer's width plus the column, so it lies in a later row. */
static int region_move(int *x, int *y) {
    const int sx = (int)(ge.region_start & 1023u), sy = (int)(ge.region_start >> 10);
    if (*x < sx || *y < sy) return 0;
    *x = ((*x ^ (sx & 1 ? 3 : 0)) - ((sx + 3) & ~3)) & 1023;
    *y -= sy;
    return 1;
}

/* Test coverage in drawing coordinates before moving the destination. */
static int drawing_pixel(int *x, int *y) {
    return pixel_in_bounds(*x, *y) && (!ge.region_start || region_move(x, y));
}

static uint32_t read_fb_raw(int x, int y) {
    if (__builtin_expect(s_wing != NULL, 0)) return s_wing->color[WING_PX(x, y)];
    uint32_t stride = ge.fbw ? ge.fbw : 512;
    uint32_t off = (uint32_t)(y * (int)stride + x);
    return (ge.fbfmt & 3) == 3 ? ge_fb_load(ge_fb_addr() + off * 4, 1)
                               : ge_fb_load(ge_fb_addr() + off * 2, 0);
}

static void write_fb_raw(int x, int y, uint32_t value) {
    if (__builtin_expect(s_wing != NULL, 0)) { s_wing->color[WING_PX(x, y)] = value; return; }
    uint32_t stride = ge.fbw ? ge.fbw : 512;
    uint32_t off = (uint32_t)(y * (int)stride + x);
    if ((ge.fbfmt & 3) == 3) ge_fb_store(ge_fb_addr() + off * 4, 1, value);
    else                     ge_fb_store(ge_fb_addr() + off * 2, 0, value);
}

/* PMSKC/PMSKA are RGBA8 masks but disable writes to native framebuffer bits. */
static uint32_t fb_write_mask_native(void) {
    int mr=(int)(ge.mask_rgb&0xFF), mg=(int)((ge.mask_rgb>>8)&0xFF);
    int mb=(int)((ge.mask_rgb>>16)&0xFF), ma=ge.mask_alpha&0xFF;
    switch (ge.fbfmt & 3) {
        case 0: return pack565(mr,mg,mb);
        case 1: return pack5551(mr,mg,mb,ma);
        case 2: return pack4444(mr,mg,mb,ma);
        default:return pack8888(mr,mg,mb,ma);
    }
}

static uint32_t apply_logic_op(uint32_t op, uint32_t oldc, uint32_t newc) {
    uint32_t alpha=newc&0xFF000000u, oldrgb=oldc&0x00FFFFFFu, rgb=newc&0x00FFFFFFu;
    switch (op & 15) {
        case 0: rgb=0; break;                case 1: rgb&=oldrgb; break;
        case 2: rgb&=~oldrgb; break;         case 3: break;
        case 4: rgb=(~rgb)&oldrgb; break;    case 5: rgb=oldrgb; break;
        case 6: rgb^=oldrgb; break;          case 7: rgb|=oldrgb; break;
        case 8: rgb=~(rgb|oldrgb); break;    case 9: rgb=~(rgb^oldrgb); break;
        case 10:rgb=~oldrgb; break;          case 11:rgb|=~oldrgb; break;
        case 12:rgb=~rgb; break;             case 13:rgb=(~rgb)|oldrgb; break;
        case 14:rgb=~(rgb&oldrgb); break;    case 15:rgb=0x00FFFFFFu; break;
    }
    return alpha | (rgb & 0x00FFFFFFu);
}

static int stencil_test_pass(int stencil) {
    int mask=(int)((ge.stencil_test>>16)&0xFF);
    int ref=((int)(ge.stencil_test>>8)&0xFF)&mask, value=stencil&mask;
    /* PSP stencil comparison is reference OP destination. */
    switch (ge.stencil_test & 7) {
        case 0:return 0; case 1:return 1; case 2:return ref==value; case 3:return ref!=value;
        case 4:return ref<value; case 5:return ref<=value; case 6:return ref>value; case 7:return ref>=value;
        default:return 1;
    }
}

static int apply_stencil_op(int op, int old) {
    int fmt=(int)(ge.fbfmt&3), ref=(int)((ge.stencil_test>>8)&0xFF);
    switch (op & 7) {
        case 0:return old; case 1:return 0; case 2:return ref; case 3:return (~old)&0xFF;
        case 4:
            if (fmt==3) return old<255?old+1:old;
            if (fmt==1) return 255;
            if (fmt==2) return old<0xF0?old+0x10:old;
            return old;
        case 5:
            if (fmt==2) return old>=0x10?old-0x10:old;
            if (fmt==1) return 0;
            return old>0?old-1:old;
        default:return old;
    }
}

/* ---- the host twin of the software renderer (Enhanced 32-bit colour, #2050) ---------------
 * ENHANCEMENT_CONTRACT.md 10.11. The switch is the Vulkan twin's: Ace Mode only, then
 * SR_GPU_TWIN_COLOR when it is set (1 full colour, native, 0 or off), else the launch line's
 * twin=on. It is decided on the first colour write the software renderer makes. With it on, each
 * colour write into a framebuffer in VRAM is computed a second time from the same source colour,
 * without dither or the 16-bit colour snap, and kept in a host slot keyed by VRAM address: one
 * slot per 2-byte unit, an 8888 pixel in the slot of its first unit. A slot also holds its
 * witness, the exact value the authentic write left in VRAM, and is valid only while VRAM still
 * holds that value in the same format. So every write the twin does not take (CPU stores, DMA,
 * uploads, the fast clear path) is caught pixel by pixel: that pixel blends against, and shows,
 * its authentic value. Block transfers within VRAM copy the slots with the bytes. The presenter
 * shows the slots (ge_twin_present_row). Nothing reads a slot back: guest VRAM, depth, stencil,
 * the tests and timing are those of the twin-off run. Texture fetches read VRAM, so a target
 * drawn from a render target takes that texture's 16-bit texels into its twin. The native twin
 * keeps the authentic colour, as the CPU presenter shows it. The twin is inert while a GPU
 * backend is registered (it has its own) and in wing passes. Off, nothing is allocated, and each
 * write site costs one predictable branch. */
#define GE_TWIN_VRAM  0x04000000u
#define GE_TWIN_UNITS (0x00200000u / 2u)
typedef struct { uint32_t rgba, wit; } GeTwinSlot;   /* the twin's RGBA8, the VRAM value it twins */
static GeTwinSlot *s_twin_slot = NULL;     /* GE_TWIN_UNITS slots */
static uint8_t *s_twin_fmt = NULL;         /* per slot: 0 empty, else the pixel format + 1 */
static int s_twin_mode = -1;               /* -1 undecided, 0 off, 1 full colour, 2 native */
static int s_twin_show_authentic = 0;      /* SR_GPU_TWIN_CAPTURE=authentic: show VRAM, not the twin */
static unsigned long long s_twin_px = 0, s_twin_units_copied = 0;

/* The slot of the pixel at guest `addr` spanning `bytes`, when it lies in the VRAM window. */
static int ge_twin_index(uint32_t addr, uint32_t bytes, uint32_t *idx) {
    const uint32_t phys = SR_PHYS(addr);
    if ((phys & 1u) || phys < GE_TWIN_VRAM || bytes > 0x00200000u || phys - GE_TWIN_VRAM > 0x00200000u - bytes)
        return 0;
    *idx = (phys - GE_TWIN_VRAM) >> 1;
    return 1;
}

static uint32_t ge_twin_rgb_bits(int fmt) {
    static const uint32_t k[4] = { 0xFFFFu, 0x7FFFu, 0x0FFFu, 0x00FFFFFFu };
    return k[fmt & 3];
}

/* A raw pixel as the CPU presenter shows it (gui.c convert_fb_pixels: each channel shifted up,
 * not replicated), with the alpha unpack_color gives. */
static uint32_t ge_twin_shown_raw(uint32_t raw, int fmt) {
    int r, g, b, a;
    unpack_color(raw, fmt, &r, &g, &b, &a);
    switch (fmt & 3) {
        case 0: r = (int)(raw & 0x1F) << 3; g = (int)((raw >> 5) & 0x3F) << 2; b = (int)((raw >> 11) & 0x1F) << 3; break;
        case 1: r = (int)(raw & 0x1F) << 3; g = (int)((raw >> 5) & 0x1F) << 3; b = (int)((raw >> 10) & 0x1F) << 3; break;
        case 2: r = (int)(raw & 0xF) << 4; g = (int)((raw >> 4) & 0xF) << 4; b = (int)((raw >> 8) & 0xF) << 4; break;
        default: break;
    }
    return pack8888(r, g, b, a);
}

static void ge_twin_free(void) {
    free(s_twin_slot); free(s_twin_fmt);
    s_twin_slot = NULL; s_twin_fmt = NULL;
}

static void ge_twin_exit(void) {
    if (s_twin_slot)
        fprintf(stderr, "TWIN: exit (software renderer, pixels=%llu, units_copied=%llu)\n",
                s_twin_px, s_twin_units_copied);
    ge_twin_free();
}

/* The slots, every one empty. 0 when the host has no memory for them. */
static int ge_twin_alloc(void) {
    static int s_exit_registered = 0;
    if (!s_twin_slot) s_twin_slot = (GeTwinSlot *)calloc(GE_TWIN_UNITS, sizeof(GeTwinSlot));
    if (!s_twin_fmt) s_twin_fmt = (uint8_t *)calloc(GE_TWIN_UNITS, 1u);
    if (!s_twin_slot || !s_twin_fmt) { ge_twin_free(); return 0; }
    memset(s_twin_fmt, 0, GE_TWIN_UNITS);
    if (!s_exit_registered) s_exit_registered = atexit(ge_twin_exit) == 0;
    return 1;
}

/* The host's report that this renderer could not make the twin the launch line asked for
 * (#2150): the runtime writes the launcher's allocation refusal event; NULL reports nothing more. */
static void (*s_twin_refused_report)(void) = NULL;

void ge_set_twin_refusal_report(void (*report)(void)) { s_twin_refused_report = report; }

/* The switch, read once (see above); the messages are the Vulkan twin's. */
static int ge_twin_decide(void) {
    s_twin_mode = 0;
#ifndef SR_GE_VRAM_DECODER_CLI
    const char *v = getenv("SR_GPU_TWIN_COLOR");
    /* The launch line asks for the twin (SR_ACE's twin=on); SR_GPU_TWIN_COLOR, when set, wins. */
    int key = g_ace_on && ace_effective()->twin;
#ifdef SR_TWIN_SELFTEST_SOFT_KEY_REQUEST   /* the selftest's failing-before: the line's twin=on is not read */
    key = 0;
#endif
    int mode = 0;
    if (!v || !v[0]) {
        mode = key;
    } else if (strcmp(v, "1") == 0) {
        mode = 1;
    } else if (strcmp(v, "native") == 0) {
        mode = 2;
    } else if (strcmp(v, "0") != 0 && strcmp(v, "off") != 0) {
        fprintf(stderr, "TWIN: refused (SR_GPU_TWIN_COLOR=%s: the values are 1, native, off and 0)\n", v);
        if (key) ace_feature_unavailable(ACE_FEATURE_TWIN, "SR_GPU_TWIN_COLOR overrides it");
        return 0;
    }
    if (mode && !g_ace_on) {
        fprintf(stderr, "TWIN: off (the host twin needs Ace Mode)\n");
        return 0;
    }
    if (!mode) {
        if (key) ace_feature_unavailable(ACE_FEATURE_TWIN, "SR_GPU_TWIN_COLOR overrides it");
        return 0;
    }
    const char *cap = getenv("SR_GPU_TWIN_CAPTURE");
    s_twin_show_authentic = cap && strcmp(cap, "authentic") == 0;
    if (!ge_twin_alloc()) {
        fprintf(stderr, "TWIN: unavailable (the software renderer could not allocate its twin): native colour\n");
        if (key) {
            ace_feature_unavailable(ACE_FEATURE_TWIN, "the software renderer could not allocate it");
            if (s_twin_refused_report) s_twin_refused_report();
        }
        return 0;
    }
    /* The selftest's failing-befores: a running twin is never confirmed (KEY_CONFIRM, the line asked
     * for it), or a twin the line did not ask for is not reported (TWIN_REPORT, SR_GPU_TWIN_COLOR). */
#if !defined(SR_TWIN_SELFTEST_SOFT_KEY_CONFIRM) && !defined(SR_TWIN_SELFTEST_SOFT_TWIN_REPORT)
    ace_set_twin_running();
#endif
    fprintf(stderr, "TWIN: on (software renderer, colour=%s)\n", mode == 1 ? "full" : "native");
    s_twin_mode = mode;
#endif
    return s_twin_mode;
}

int ge_twin_set_mode(int mode) {
    if (mode <= 0 || mode > 2) {
        ge_twin_free();
        s_twin_mode = mode < 0 ? -1 : 0;
        return s_twin_mode;
    }
    if (!ge_twin_alloc()) { s_twin_mode = 0; return 0; }
    s_twin_mode = mode;
    return mode;
}

int ge_twin_mode(void) { return s_twin_mode; }

/* The twin of one colour write (compose_px_rgba): the source colour (r, g, b, src_a), the VRAM
 * value before the write, the value written (fin) and the write mask. The twin's alpha is the
 * alpha fin holds: a 16-bit target's alpha bits are its stencil, and the Vulkan twin snaps them
 * to the target's format too, so destination-alpha blends read what the guest's stencil holds. */
static __attribute__((noinline)) void ge_twin_compose(int x, int y, int r, int g, int b, int src_a,
                                                     uint32_t oldraw, uint32_t fin, uint32_t mask) {
    if (s_twin_mode < 0 && !ge_twin_decide()) return;
    const int fmt = (int)(ge.fbfmt & 3);
    const uint32_t bpp = fmt == 3 ? 4u : 2u, stride = ge.fbw ? ge.fbw : 512;
    uint32_t idx;
    if (!ge_twin_index(ge_fb_addr() + (uint32_t)(y * (int)stride + x) * bpp, bpp, &idx)) return;
    s_twin_px++;
    if (fmt == 3) s_twin_fmt[idx + 1] = 0;   /* an 8888 pixel's second unit holds no slot */
    /* A masked colour write keeps some old bits: the pixel shows its authentic value. */
    if (mask & ge_twin_rgb_bits(fmt)) { s_twin_fmt[idx] = 0; return; }
    uint32_t rgba;
    if (s_twin_mode == 2) {
        rgba = ge_twin_shown_raw(fin, fmt);
    } else {
        int dr, dg, db, da;
        if (s_twin_fmt[idx] == (uint8_t)(fmt + 1) && s_twin_slot[idx].wit == oldraw) {
            const uint32_t t = s_twin_slot[idx].rgba;
            dr = (int)(t & 0xFF); dg = (int)((t >> 8) & 0xFF); db = (int)((t >> 16) & 0xFF); da = (int)(t >> 24);
        } else {
            unpack_color(oldraw, fmt, &dr, &dg, &db, &da);
        }
        if (fmt == 0) da = 0;
        if (ge.clear) {
            if (!(ge.clear_mode & 0x100)) { r = dr; g = dg; b = db; }
        } else if (ge.blend_enable) {
            ge_blend_rgb(&r, &g, &b, src_a, dr, dg, db, da);
        }
        /* no dither, no 16-bit colour snap */
        rgba = pack8888(clamp8(r), clamp8(g), clamp8(b), 0);
        if (ge.logic_op_enable && !ge.clear)
            rgba = apply_logic_op(ge.logic_op, pack8888(dr, dg, db, da), rgba);
        int ur, ug, ub, ua;
        unpack_color(fin, fmt, &ur, &ug, &ub, &ua);
        rgba = (rgba & 0x00FFFFFFu) | ((uint32_t)ua << 24);
    }
    s_twin_slot[idx].rgba = rgba;
    s_twin_slot[idx].wit = fin;
    s_twin_fmt[idx] = (uint8_t)(fmt + 1);
}

/* The twin of a stencil-only write (write_stencil_px): a valid slot takes the alpha and the
 * witness of the value written (fin); its colour bits did not change. */
static __attribute__((noinline)) void ge_twin_stencil(int x, int y, uint32_t oldraw, uint32_t fin) {
    const int fmt = (int)(ge.fbfmt & 3);
    const uint32_t bpp = fmt == 3 ? 4u : 2u, stride = ge.fbw ? ge.fbw : 512;
    uint32_t idx;
    if (!ge_twin_index(ge_fb_addr() + (uint32_t)(y * (int)stride + x) * bpp, bpp, &idx)) return;
    if (s_twin_fmt[idx] != (uint8_t)(fmt + 1) || s_twin_slot[idx].wit != oldraw) return;
    int r, g, b, a;
    unpack_color(fin, fmt, &r, &g, &b, &a);
    s_twin_slot[idx].rgba = (s_twin_slot[idx].rgba & 0x00FFFFFFu) | ((uint32_t)a << 24);
    s_twin_slot[idx].wit = fin;
}

/* The twin of one block-transfer row (ge_block_transfer): `bytes` copied from guest `src` to
 * `dst`. Within VRAM the slots move with the bytes, so a copied slot keeps a witness VRAM holds.
 * From outside VRAM the destination slots are emptied: those pixels show their new bytes. */
static __attribute__((noinline)) void ge_twin_copy_row(uint32_t dst, uint32_t src, uint32_t bytes) {
    uint32_t di, si;
    if (!bytes || !ge_twin_index(dst, bytes, &di)) return;
    const uint32_t n = bytes >> 1;
    if (ge_twin_index(src, bytes, &si)) {
        memmove(&s_twin_slot[di], &s_twin_slot[si], (size_t)n * sizeof(GeTwinSlot));
        memmove(&s_twin_fmt[di], &s_twin_fmt[si], n);
        s_twin_units_copied += n;
    } else {
        memset(&s_twin_fmt[di], 0, n);
    }
}

/* The twin of a block-transfer row through a swizzled VRAM mirror (ge_transfer_row_any_view):
 * the destination slots of each piece are emptied, so those pixels show their new bytes. */
static __attribute__((noinline)) void ge_twin_clear_any_view(uint32_t dst, uint32_t bytes) {
    while (bytes != 0u) {
        const uint32_t run = sr_guest_host_run(dst, bytes);
        uint32_t di;
        if (sr_vram_cpu_aperture(dst) && ge_twin_index(sr_vram_cpu_address(dst), run, &di))
            memset(&s_twin_fmt[di], 0, run >> 1);
        dst += run;
        bytes -= run;
    }
}

int ge_twin_present_row(uint32_t fbaddr, int fmt, uint32_t stride, int y, uint32_t *out_rgba, int width) {
#ifdef SR_GE_VRAM_DECODER_CLI
    (void)fbaddr; (void)fmt; (void)stride; (void)y; (void)out_rgba; (void)width;
    return 0;
#else
    if (s_twin_mode <= 0 || s_twin_show_authentic || s_gpu || !s_twin_slot || !out_rgba || fmt < 0 || fmt > 3 || y < 0 ||
        width <= 0 || width > 0x10000)
        return 0;
    if (!stride) stride = 512;
    const uint32_t bpp = fmt == 3 ? 4u : 2u;
    const uint64_t row_off = (uint64_t)(uint32_t)y * stride * bpp;
    uint32_t idx;
    if (row_off > 0x00200000u || !ge_twin_index(fbaddr + (uint32_t)row_off, (uint32_t)width * bpp, &idx))
        return 0;
    const uint32_t base = fbaddr + (uint32_t)row_off;
    for (int x = 0; x < width; x++, idx += bpp >> 1) {
        /* the presenter's own loads: sr_r16, never sr_r32's GE status word at 0x04084000 */
        const uint32_t a = base + (uint32_t)x * bpp;
        uint32_t raw = sr_r16(a);
        if (fmt == 3) raw |= (uint32_t)sr_r16(a + 2u) << 16;
        out_rgba[x] = s_twin_fmt[idx] == (uint8_t)(fmt + 1) && s_twin_slot[idx].wit == raw
                    ? s_twin_slot[idx].rgba : ge_twin_shown_raw(raw, fmt);
    }
    return 1;
#endif
}

static void write_stencil_px(int x, int y, int stencil) {
    if ((ge.fbfmt&3)==0) return;
    uint32_t oldraw=read_fb_raw(x,y);
    int r,g,b,a; unpack_color(oldraw,ge.fbfmt&3,&r,&g,&b,&a);
    uint32_t newraw=pack_fb(r,g,b,stencil), mask=fb_write_mask_native();
    const uint32_t fin=(newraw&~mask)|(oldraw&mask);
    write_fb_raw(x,y,fin);
    if (__builtin_expect(s_twin_mode > 0, 0) && !s_wing && !s_gpu) ge_twin_stencil(x,y,oldraw,fin);
}

static void compose_px_rgba(int x, int y, int r, int g, int b, int src_a, int stencil) {
    if (s_stat_on > 0 && s_in3d && !ge.clear && s_pxpass < 6) {
        s_pxpass++;
        fprintf(stderr, "PXPASS f=%" PRIu32 " xy=(%d,%d) rgba=(%d,%d,%d,%d) fbp=0x%08" PRIx32 " blend=%d/%06" PRIx32 "\n",
                s_ge_frame, x, y, r, g, b, src_a, ge.fbp, ge.blend_enable, ge.blend_mode);
    }
    /* Centre-pixel composition trace: every write to (240,136), in order, shows what each
     * frame layer contributes and what finally covers the scene. */
    if (s_stat_on > 0 && x == 240 && y == 136 && s_pxc < 32) {
        s_pxc++;
        fprintf(stderr, "PXC f=%" PRIu32 " rgba=(%d,%d,%d,%d) clear=%d in3d=%d tex=%d blend=%d/%06" PRIx32 " fixab=%06" PRIx32 "/%06" PRIx32 " vtype=0x%06" PRIx32 " fbp=0x%08" PRIx32 "\n",
                s_ge_frame, r, g, b, src_a, ge.clear, s_in3d, ge.tex_enable,
                ge.blend_enable, ge.blend_mode, ge.blend_fixa, ge.blend_fixb, ge.vtype, ge.fbp);
    }
    const int r0 = r, g0 = g, b0 = b;   /* the source colour, for the host twin */
    uint32_t oldraw=read_fb_raw(x,y);
    int dr,dg,db,da; unpack_color(oldraw,ge.fbfmt&3,&dr,&dg,&db,&da);
    /* A 565 pixel has no alpha bits; blending reads its alpha as 0 (read_fb_px). */
    if ((ge.fbfmt & 3) == 0) da = 0;
    if (ge.clear) {
        int write_color = (ge.clear_mode & 0x100) != 0;
        int write_alpha = (ge.clear_mode & 0x200) != 0;
        if (!write_color && !write_alpha) return;
        if (!write_color) { r=dr; g=dg; b=db; }
        if (!write_alpha) stencil=da;
    } else {
        if (ge.blend_enable) {
            ge_blend_rgb(&r, &g, &b, src_a, dr, dg, db, da);
        }
    }
    /* Dither precedes clamping and logic, and applies in clear mode and RGBA8888 too. A clear
     * that does not write colour keeps the colour it clears over, so no dither moves it
     * (no PSP capture has a dithered colour-off clear; this keeps the rule above). */
    if (ge.dither_enable && !(ge.clear && (ge.clear_mode & 0x100) == 0)) {
        const int dx = s_raster_mutant == GE_RASTER_MUTANT_DITHER_SHIFTED ? x + 1 : x;
        const int dy = s_raster_mutant == GE_RASTER_MUTANT_DITHER_SHIFTED ? y + 1 : y;
        int d=ge.dith[dy&3][dx&3]; r=clamp8(r+d); g=clamp8(g+d); b=clamp8(b+d);
    }
    uint32_t rgba=pack8888(clamp8(r),clamp8(g),clamp8(b),clamp8(stencil));
    if (ge.logic_op_enable && !ge.clear)
        rgba=apply_logic_op(ge.logic_op,pack8888(dr,dg,db,da),rgba);
    r=(int)(rgba&0xFF); g=(int)((rgba>>8)&0xFF); b=(int)((rgba>>16)&0xFF);
    stencil=(int)((rgba>>24)&0xFF);
    uint32_t c=pack_fb(r,g,b,stencil), mask=fb_write_mask_native();
    const uint32_t fin=(c&~mask)|(oldraw&mask);
    write_fb_raw(x,y,fin);
    /* The host twin (#2050; off: s_twin_mode is 0 after the first write) */
    if (__builtin_expect(s_twin_mode != 0, 0) && !s_wing && !s_gpu)
        ge_twin_compose(x,y,r0,g0,b0,src_a,oldraw,fin,mask);
    if (s_wing) return;   /* host-only: the guest's pixel and list counters stay its own */
    g_ge_pixels++;
    if (s_in3d) s_stat.px3d++; else s_stat.px2d++;
    if (s_stat_on > 0) {
        if (s_in3d && r == 0 && g == 0 && b == 0) s_stat.blk3d++;
        uint32_t fba = ge_fb_addr();
        for (int i = 0; i < 4; i++) {
            if (s_stat.fbn[i] == 0 || s_stat.fbs[i] == fba) { s_stat.fbs[i] = fba; s_stat.fbn[i]++; break; }
        }
    }
    extern unsigned long g_list_writes, g_list_nonblack, g_list_clearpx;
    g_list_writes++;
    if (r | g | b) g_list_nonblack++;
    if (ge.clear) g_list_clearpx++;
}

static void put_px_rgba(int x, int y, int r, int g, int b, int a) {
    if (drawing_pixel(&x, &y)) compose_px_rgba(x,y,r,g,b,a,a);
}

/* PSP-GE-EXACT-008 (#3249). Clear skips the fragment tests, but keeps the scissor and pixel masks. */
static void clear_px(int x, int y, float z, int r, int g, int b, int a) {
    if (!drawing_pixel(&x, &y)) return;
    if (ge.clear_mode & 0x400) {
        if (s_wing) s_wing->depth[WING_PX(x, y)] = clamp_z(z);
        else zbuf_write_px(x, y, clamp_z(z));
    }
    if (ge.clear_mode & 0x300) compose_px_rgba(x, y, r, g, b, a, a);
}

/* A clipped rectangle in linear VRAM. With no region move each row stays
 * inside the stride. At most 272 rows of a 16-bit stride fit in uint32_t. */
static uint8_t *direct_rect(int x, int y, int w, int h, unsigned bpp) {
    if (s_2d_disabled || s_wing || ge.region_start || s_stat_on > 0 || s_twin_mode != 0 ||
        w <= 0 || h <= 0 || ge.fbw > 0xFFFFu) return NULL;
    const uint32_t stride = ge.fbw ? ge.fbw : 512u;
    return ge_fb_host(ge_fb_addr() + (y * stride + x) * bpp, ((h - 1) * stride + w) * bpp);
}

static uint8_t *direct_rgba(int x, int y, int w, int h, int use_z) {
    if (ge.clear || (ge.fbfmt & 3) != 3 || use_z || ge.stencil_enable || ge.logic_op_enable ||
        ge.dither_enable || ge.mask_rgb || ge.mask_alpha || (ge.blend_enable && ge.blend_mode != 0x32))
        return NULL;
    uint8_t *p = direct_rect(x, y, w, h, 4);
    if (p) s_2d_paths |= 2;
    return p;
}

/* shade has already applied the alpha and colour tests. Keep destination
 * stencil and round the two blend products separately (PSP-GE-RASTER-001). */
static inline void direct_pixel(uint8_t *p, int r, int g, int b, int a) {
    uint32_t old;
    memcpy(&old, p, 4);
    if (ge.blend_enable) {
        r = blend_chan(r, old & 255, a, 255 - a, 0);
        g = blend_chan(g, (old >> 8) & 255, a, 255 - a, 0);
        b = blend_chan(b, (old >> 16) & 255, a, 255 - a, 0);
    }
    const uint32_t c = pack8888(clamp8(r), clamp8(g), clamp8(b), old >> 24);
    memcpy(p, &c, 4);
    s_fb_direct_accesses += 3;   /* stencil read, composition read and write */
    g_ge_pixels++;
    if (s_in3d) s_stat.px3d++; else s_stat.px2d++;
    g_list_writes++;
    if (c & 0xFFFFFFu) g_list_nonblack++;
}

/* Ordered PSP stencil/depth commit. Alpha/color tests and fog have already run in shade(). */
static void put_px_rgba_tested(int x, int y, uint16_t pz, int use_z,
                               int r, int g, int b, int src_a) {
    if (!drawing_pixel(&x, &y)) return;
    int dr,dg,db,stencil; read_fb_px(x,y,&dr,&dg,&db,&stencil);
    if (ge.stencil_enable && !stencil_test_pass(stencil)) {
        write_stencil_px(x,y,apply_stencil_op((int)(ge.stencil_op&7),stencil));
        return;
    }
    if (use_z && !ztest_compare_px(x,y,pz)) {
        if (ge.stencil_enable)
            write_stencil_px(x,y,apply_stencil_op((int)((ge.stencil_op>>8)&7),stencil));
        return;
    }
    if (use_z && !ge.zwrite_disable) {
        if (__builtin_expect(s_wing != NULL, 0)) s_wing->depth[WING_PX(x, y)] = pz;
        else zbuf_write_px(x, y, pz);
    }
    if (ge.stencil_enable)
        stencil=apply_stencil_op((int)((ge.stencil_op>>16)&7),stencil);
    compose_px_rgba(x,y,r,g,b,src_a,stencil);
}

/* A rasterized vertex (GeVtx, ge_shared.h): screen position, reciprocal clip-w (for
 * persp-correct interp), UV, colour, per-vertex fog factor (1 = no fog). In transform
 * mode u/v are stored pre-multiplied by rw (texel coords over w). */
typedef GeVtx Vtx;

/* Whether points in the current through-mode vertex format are drawn: not with 8-bit positions,
 * which draw nothing (read_pos_one). Only triangles were measured. */
static int through_points_drawn(void) { return ((ge.vtype >> 7) & 3u) != 1u; }

/* Texture off during a textured continuation leaves the last coordinate in use (#5776). */
static struct { int held, proj; float u, v, q; } s_prim_uv;

static void load_vtx(uint32_t addr, const VFmt *vf, Vtx *o) {
    vtx_linear_begin(addr, vf);
    float pz; read_pos(addr, vf, &o->x, &o->y, &pz);
    o->z = pz; o->rw = 1.0f; o->fog = 1.0f;
    o->proj = 0; o->rq = 1.0f; o->highlight = 0u;
    if (s_prim_uv.held) {
        o->u = s_prim_uv.u; o->v = s_prim_uv.v;
        if (s_prim_uv.proj) ge_tex_divide(1, s_prim_uv.q, ge.tex_w, ge.tex_h, &o->u, &o->v);
    } else read_tc(addr, vf, &o->u, &o->v);
    read_color(addr, vf, &o->r, &o->g, &o->b, &o->a);
    vtx_linear_end();
    if (s_primitive_profile_counting) {
        s_cpu_profile_stats.primitive_profile_actual_decoded_vertices++;
        s_cpu_profile_stats.primitive_profile_actual_through_vertices++;
        primitive_profile_finish_fetch();
    }
}

static uint32_t index_value(uint32_t ibase, int idxfmt, int i) {
    switch (idxfmt) {
        case 1: return MEM_R8(ibase+(uint32_t)i);
        case 2: return MEM_R16(ibase+(uint32_t)i*2);
        case 3: return MEM_R32(ibase+(uint32_t)i*4) & 0xFFFFu;   /* the low half counts (#5691) */
        default: return (uint32_t)i;
    }
}

/* pspautotests gpu/vertices/carry. One format covers the draw, so only the last
 * reference can change what the next draw reads. Keep the readers pure: a cache
 * hit, trace, preview or declined GPU draw must not change the fetch order. */
static void carry_vertex(uint32_t base, uint32_t indices, int fmt, int count, const VFmt *v) {
    if (!count || (v->tc_off < 0 && v->nrm_off < 0)) return;
    uint32_t i = (uint32_t)count - 1;
    if (fmt) {
        const uint32_t size = 1u << (fmt - 1);
        if (!sr_inrange_n(indices + i * size, size)) return;
        i = index_value(indices, fmt, count - 1);
    }
    const uint32_t addr = base + i * (uint32_t)v->stride;
    if (!sr_inrange_n(addr, (uint32_t)v->stride)) return;
    vtx_linear_begin(addr, v);
    if (v->tc_off >= 0) read_tc(addr, v, &ge.last_uv[0], &ge.last_uv[1]);
    if (v->nrm_off >= 0) read_raw_nrm(addr, v, &ge.last_normal[0], &ge.last_normal[1], &ge.last_normal[2]);
    vtx_linear_end();
}

/* Claim the sparse profile slot of one vertex decode (the vertex cache claims only on a miss,
 * so claims stay one per decode). */
static void primitive_profile_begin_vertex(void) {
    if (s_primitive_profile_counting) {
        int phase = primitive_profile_claim_vertex();
        s_primitive_profile_pending_phase = phase;
        s_primitive_profile_pending_started =
            phase == GE_PRIM_PROFILE_VERTEX_FETCH_DECODE ? SR_HOST_CLOCK() : 0;
    }
}

static uint32_t prim_vtx_addr(uint32_t vbase, uint32_t ibase, int idxfmt, int i, int stride) {
    primitive_profile_begin_vertex();
    uint32_t vi = idxfmt ? index_value(ibase, idxfmt, i) : (uint32_t)i;
    return vbase + vi * (uint32_t)stride;
}

/* Programmable alpha test (ALPHATEST 0xDB: func | ref<<8 | mask<<16). */
static int alpha_test(int a) {
    if (!ge.atest_enable) return 1;
    static int noatest = -1;
    if (noatest < 0) noatest = getenv("SR_NOATEST") ? 1 : 0;
    if (noatest) return 1;
    int pass = ge_alpha_test_compare(ge.atest, a);
    if (!pass) s_stat.afail++;
    return pass;
}

static int color_test(int r, int g, int b) {
    if (!ge.color_test_enable) return 1;
    uint32_t mask=ge.color_test_mask&0x00FFFFFFu;
    uint32_t value=pack8888(r,g,b,0)&mask;
    uint32_t ref=ge.color_ref&mask;
    switch (ge.color_test&3) {
        case 0:return 0;
        case 1:return 1;
        case 2:return value==ref;
        case 3:return value!=ref;
        default:return 1;
    }
}

/* Compute final pixel colour from interpolated texcoord+colour+fog.
 * `rho2` is tex_footprint_rho2() of the texel coordinate (0 for a point), `auto16` the
 * automatic level of detail before the bias (tex_detail16), `q` the 1/w the level of detail
 * reads (1 in through mode).
 * `highlight` (GeVtx::highlight, 0 for most draws) is added after the texture function, held at 255.
 * `fog` is fixed-point 0..256 (256 = no fog). Returns 0 if the alpha test rejects. */
static int shade(float u, float fv, float rho2, int auto16, float q, int fog,
                 int vr, int vg, int vb, int va, uint32_t highlight, int *or_, int *og, int *ob, int *oa) {
    int r, g, b, a;
    int dbg_ta = -1;
    if (ge.tex_enable && !ge.clear && ge.tex_addr) {
        int tr, tg, tb, ta;
        /* With mip levels off the footprint picks the minification or magnification filter,
         * as before they were modelled. With them on, the level of detail picks it, as in
         * GL and Vulkan (above 0: minified), so a bias or a constant level moves the choice
         * with the level and the Vulkan sampler makes the same one (#1373; the filter choice
         * is unmeasured on a PSP: every PSP-GE-MIP-001 level is one colour). */
        uint32_t level = 0u;
        int frac = 0, minifying = rho2 > 1.0f;
        if (ge_tex_mip_active(&ge)) {
            int detail16 = tex_detail16(auto16, q);
            ge_tex_level_pick(detail16, ge.tex_filter, ge.tex_max_level, &level, &frac);
            minifying = detail16 > 0;
        }
        sample_tex_f(u, fv, minifying, level, frac, &tr, &tg, &tb, &ta);
        dbg_ta = ta;
        const int vc[4] = { vr, vg, vb, va }, tc[4] = { tr, tg, tb, ta };
        int fc[4];
        ge_tex_func_apply(ge.tex_func, ge.tex_env, vc, tc, fc);
        r = fc[0]; g = fc[1]; b = fc[2]; a = fc[3];
    } else { r=vr; g=vg; b=vb; a=va; }
    if (highlight) {
        r = clamp8(r + (int)(highlight & 0xFFu));
        g = clamp8(g + (int)((highlight >> 8) & 0xFFu));
        b = clamp8(b + (int)((highlight >> 16) & 0xFFu));
    }
    if (!ge.clear) {
        if (!alpha_test(a)) {
            if (s_stat_on > 0 && s_in3d)
                atex_note((ge.tex_enable && ge.tex_addr) ? ge.tex_addr : 0, 0);
            if (s_stat_on > 0 && s_in3d && s_ashade < 8) {
                s_ashade++;
                /* For CLUT formats also show the sampled index byte and its raw palette entry,
                 * plus texture geometry -- distinguishes "texture really is transparent here"
                 * from "wrong texel/palette decode". */
                uint32_t rawidx = 0, rawpal = 0;
                if (ge.tex_fmt == 4 || ge.tex_fmt == 5) {
                    uint32_t stride2 = ge.tex_bufw ? ge.tex_bufw : (uint32_t)ge.tex_w;
                    uint32_t tu = (uint32_t)tex_coord((int)u, ge.tex_w, ge.tex_wrap & 1);
                    uint32_t tv = (uint32_t)tex_coord((int)fv, ge.tex_h, (ge.tex_wrap >> 8) & 1);
                    rawidx = MEM_R8(ge.tex_addr + texel_offset(stride2, tu, tv, ge.tex_fmt == 4 ? 4 : 8));
                    if (ge.tex_fmt == 4) rawidx = (tu & 1) ? (rawidx >> 4) : (rawidx & 0xF);
                    uint32_t shift2 = (ge.clut_fmt >> 2) & 0x1F, mask2 = (ge.clut_fmt >> 8) & 0xFF;
                    uint32_t cidx = ((rawidx >> shift2) & mask2);
                    if ((ge.clut_fmt & 3) == 3) memcpy(&rawpal, &ge.clutram[(cidx * 4) & 2047], 4);
                    else { uint16_t p16; memcpy(&p16, &ge.clutram[(cidx * 2) & 2047], 2); rawpal = p16; }
                }
                fprintf(stderr, "ASHADE f=%" PRIu32 " va=%d ta=%d out_a=%d texfunc=0x%06" PRIx32 " texfmt=%" PRIu32 " clutfmt=0x%06" PRIx32 " texaddr=0x%08" PRIx32 " atest=0x%06" PRIx32 " uv=(%.1f,%.1f) tmm=0x%03" PRIx32 " vtype=0x%06" PRIx32 " tsc=(%g,%g) toff=(%g,%g) tw=%d th=%d bufw=%" PRIu32 " swz=%d idx=0x%02" PRIx32 " pal=0x%08" PRIx32 " lit=%d mupd=%" PRIu32 " ama=%d ala=%d\n",
                        s_ge_frame, va, dbg_ta, a, ge.tex_func, ge.tex_fmt, ge.clut_fmt,
                        ge.tex_addr, ge.atest, u, fv, ge.tex_map_mode, ge.vtype,
                        ge.tex_scale_u, ge.tex_scale_v, ge.tex_off_u, ge.tex_off_v,
                        ge.tex_w, ge.tex_h, ge.tex_bufw, ge.tex_swizzle, rawidx, rawpal,
                        ge.lighting_enable, ge.mat_update,
                        ge.material_alpha_set ? ge.material_alpha : -1, ge.amb_alpha);
                /* Once per window: the first 16 CLUT entries and 16 raw texels, to tell a
                 * garbled/missing palette or texture upload from a wrong-texel decode. */
                if (s_ashade == 1 && (ge.tex_fmt == 4 || ge.tex_fmt == 5)) {
                    fprintf(stderr, "ACLUT f=%" PRIu32 " addr=0x%08" PRIx32 " pal0..15=", s_ge_frame, ge.clut_addr);
                    for (int ci = 0; ci < 16; ci++) {
                        uint32_t pv;
                        if ((ge.clut_fmt & 3) == 3) memcpy(&pv, &ge.clutram[(ci * 4) & 2047], 4);
                        else { uint16_t p16; memcpy(&p16, &ge.clutram[(ci * 2) & 2047], 2); pv = p16; }
                        fprintf(stderr, "%08" PRIx32 "%s", pv, ci == 15 ? "" : ",");
                    }
                    fprintf(stderr, " tex0..15=");
                    for (int ti = 0; ti < 16; ti++)
                        fprintf(stderr, "%02x%s", MEM_R8(ge.tex_addr + (uint32_t)ti), ti == 15 ? "\n" : "");
                }
            }
            return 0;
        }
        if (s_stat_on > 0 && s_in3d) {
            atex_note((ge.tex_enable && ge.tex_addr) ? ge.tex_addr : 0, 1);
            if (fog == 0) s_stat.fog0++; else if (fog >= 256) s_stat.fogfull++;
        }
        if (fog < 256) {  /* mix toward fog colour; alpha unaffected */
            /* The factor F is the fog value times 256, truncated, at most 255, and the mix is
             * ((c + 1) F + (fog + 1)(255 - F)) / 256 truncated (PSP-GE-RASTER-001 fog-*). */
            int fr=(int)(ge.fog_color&0xFF), fg=(int)((ge.fog_color>>8)&0xFF), fb=(int)((ge.fog_color>>16)&0xFF);
            int f = fog > 255 ? 255 : fog;
            r = ge_fog_mix(r, fr, f);
            g = ge_fog_mix(g, fg, f);
            b = ge_fog_mix(b, fb, f);
        }
        /* Fog precedes the color test on the PSP fragment pipeline. */
        if (!color_test(r,g,b)) return 0;
    }
    *or_=r; *og=g; *ob=b; *oa=a;
    return 1;
}

/* ---- Unified triangle rasterizer ----
 * Incremental edge functions: each barycentric weight is affine in screen x/y, so it is
 * evaluated once per row and stepped per pixel; all interpolants step the same way.
 * The bounding box is pre-clipped against the screen and scissor rect.
 * persp=1 (transform-mode): back-face culling, perspective-correct UV, depth test, fog.
 * persp=0 (through-mode): affine UV; depth test only if the list enabled it. */
/* SR_PIXWHO=x,y probe pixel (shared by the triangle, sprite and clear paths). */
static int s_who_x = -2, s_who_y = -2;
static void who_init(void) {
    if (s_who_x != -2) return;
    const char *wp = getenv("SR_PIXWHO");
    s_who_x = s_who_y = -1;
    int x, y;
    if (wp && sscanf(wp, "%d,%d", &x, &y) == 2 && x >= 0 && y >= 0) {
        s_who_x = x;
        s_who_y = y;
    }
}

/* Fail closed on a non-finite vertex at the ONE point every rasterized primitive passes
 * (ge_vtx_finite, the same predicate the Vulkan capture seam applies, so the two GE paths
 * cannot disagree). Transform mode already carries the stronger upstream verdict CVtx::nf
 * (clip position, projected screen position and lit colour) and drops before it gets here;
 * this gate covers what that verdict cannot see:
 *   - THROUGH mode, where load_vtx reads raw screen coordinates straight out of guest VRAM
 *     with no finiteness test at all - without this gate, a NaN float a game writes into a
 *     through vertex reaches both rasterizers unchecked;
 *   - patch/spline tessellation, whose control-point evaluation writes the position
 *     straight into a Vtx;
 *   - a clip-created vertex whose interpolation overflowed.
 * A NaN here is fatal to the rasterizer: the acceptance tests all compare false against it
 * and the edge functions become unbounded, and on the GPU a NaN gl_Position has an
 * undefined fixed-function clipper verdict.
 * The same gate drops a finite vertex whose screen x or y lies past GE_RASTER_COORD_LIMIT.
 * Only through mode and patch output can carry one (a transform-mode vertex past the
 * 4096 grid is dropped upstream): the software rasterizers convert positions to int and
 * form 64-bit edge products of 28.4 coordinates, and past that limit a conversion or a
 * product leaves the range C defines, so the coverage would be whatever the host made of
 * it. What the PSP's GE does with such a vertex is NOT_MEASURED either, so it is dropped
 * before both paths and counted apart. Returns 1 (and counts the dropped primitive) when
 * any of the given vertices fails; pass NULL for the unused corners. */
#define GE_RASTER_COORD_LIMIT 16777216.0f   /* 2^24 pixels; past it a float skips whole pixels */
static int vtx_unrepresentable(const Vtx *v) {
    return v && (fabsf(v->x) > GE_RASTER_COORD_LIMIT || fabsf(v->y) > GE_RASTER_COORD_LIMIT);
}
static int vtx_nonfinite(const Vtx *a, const Vtx *b, const Vtx *c) {
    if (!((!a || ge_vtx_finite(a)) && (!b || ge_vtx_finite(b)) && (!c || ge_vtx_finite(c)))) {
        s_stat.nonfinite++;   /* counted apart from nearclip: a separate rejection reason */
        return 1;
    }
    if (vtx_unrepresentable(a) || vtx_unrepresentable(b) || vtx_unrepresentable(c)) {
        s_stat.unrepresentable++;
        return 1;
    }
    return 0;
}

/* ---- GE time model (opt-in, SR_GE_TIMING=1; issues #1296 and #6092) ----------------------
 *
 * hle.c owns the GE timeline and list completion.  This block charges the work each
 * ge_run_list call hands the GE, in GE clocks.  The GE clock is the bus clock (measured: every
 * cost at 333/166 MHz is 0.665x its 222/111 MHz value), so hle.c converts clocks to guest time
 * with the emulated bus clock.
 *
 * Every coefficient comes from one PSP-3000 (system software 6.61) in the game context, run by
 * the PSP oracle probe; docs/HARDWARE_ORACLE.md has the tables.  A constant names its source:
 *   PSP-GE-TIMING-001  CASE=ge-timing, boot 46, 2026-10-27 (cells T0..T15, issue #1296)
 *   PSP-GE-TIME-001    CASE=ge-time-vertex, boot 464, 2026-12-28 (three values corrected by the
 *                      second boot, 2027-01-01, in a comment on issue #6092)
 *   PSP-GE-TIME-002    CASE=ge-time-through, boot 472, 2026-12-28
 *   PSP-GE-TIME-003    CASE=ge-time-texture, boot 474, 2026-12-28 (its list stopped early)
 *   PSP-GE-TIME-004    CASE=ge-time-fill, boot 476, 2026-12-28
 *   PSP-GE-TIME-005    CASE=ge-time-misc, boot 466, 2026-12-28 (its list stopped early)
 * "Fit" means a rule fitted to those cells, not something the PSP showed by itself.  The selftest
 * tests/native/ge_time_model_selftest.c runs every published cell and prints how far off it is.
 *
 * Structure:
 *   list  = GE_T_LIST_CLK (an empty list, enqueue to finish; hle.c charges it)
 *         + GE_T_WORD_CLK per other command word
 *         + per PRIM: for each primitive, max(its vertex work, its pixel work); the PRIM's own
 *           set-up counts as vertex work of its first primitive
 *         + per patch: max(its sections' work, its triangles' pixel work)
 *         + palette loads and block transfers, serially.
 *   The overlap is taken for each primitive, not across a PRIM: no cell shows one large fill hiding
 *   the vertex work of other primitives beyond the little of GE_T_LEAD_CLK.
 *   Pixel work is the sum over the rows a primitive covers: the row's fill, by the blocks of the
 *   target it touches, and the lines of the texture cache it has to load.
 *   A depth-rejected pixel costs what a drawn one does (PSP-GE-TIME-004 z-fail-*, untextured).
 *   Not modelled: clipping and culling add no work, and the CPU-side cost of the enqueue call
 *   (measured about 10 us while the GE is busy) is the caller's, not the GE's.  "The GE time
 *   model" in docs/DEBUGGING.md lists what else is missing, and the PSP test for each.
 *
 * UNMEASURED_NEAREST: a class no run measured is charged as the structurally nearest measured
 * class, and every such use carries this tag and names the class it borrows.  It is a stand-in
 * until a cell measures it, never a measured value. */
#define GE_T_LIST_CLK          1665.0  /* PSP-GE-TIMING-001 T0, 2026-10-27: empty list, enqueue to finish interrupt */
#define GE_T_WORD_CLK          2.03    /* PSP-GE-TIMING-001 T1-T3, 2026-10-27: one command word (NOP, state, matrix) */
#define GE_T_PRIM_CLK          58.0    /* PSP-GE-TIMING-001 T6 per PRIM, 2026-10-27: one PRIM beyond its command word */
#define GE_T_LEAD_CLK          64.0    /* PSP-GE-TIME-002 line-32x0, 2026-12-28: how far vertex work runs ahead of the pixels (fit) */
#define GE_T_XFER_RAM_CLK      0.68    /* PSP-GE-TIMING-001 T14, 2026-10-27: block transfer per byte, RAM to eDRAM */
#define GE_T_XFER_EDRAM_CLK    0.44    /* PSP-GE-TIMING-001 T14, 2026-10-27: block transfer per byte, eDRAM to eDRAM */

/* One vertex.  PSP-GE-TIME-001 and -002, 2026-12-28.  The published numbers hold a PRIM and its words, 0.09 clocks for
 * each of its 768 vertices; here those are charged apart, so these are less by that much (0.512 a byte there is 0.51). */
#define GE_T_VTX_BYTE_CLK      0.51    /* -001, -002: reading a vertex, per byte, every morph target counted (fit) */
#define GE_T_VTX_MIN_CLK       4.97    /* -001 c-pos16, p8-uv8; -002 tri-p16: no vertex costs less */
#define GE_T_VTX_BYTES3_CLK    9.37    /* -001 c-pos8: a lone 8-bit position, off the rule by bytes */
#define GE_T_VTX_BYTES10_CLK   5.81    /* -001 p16-uv16, p16-n8; -002 tri-p16-uv16, sprite-uv16: 10 bytes, off the rule */
#define GE_T_VTX_MORPH_CLK     3.88    /* -001 morph2-p16: no morph target costs less */
#define GE_T_IDX_CLK           31.35   /* -001 i16 to i8-pos8, p16-all16-i16: an indexed vertex (fit) */
#define GE_T_IDX_BYTE_CLK      1.3     /* the same cells: per byte of the index (fit) */
#define GE_T_IDX_VTX_BYTE_CLK  0.38    /* the same cells: per byte of the vertex (fit) */
#define GE_T_WEIGHT_CLK        3.6     /* -001 c-w32-1 to w8-8: a skinned vertex (fit) */
#define GE_T_WEIGHT_EACH_CLK   6.95    /* the same cells: per weight, of 8, 16 or 32 bits alike (fit) */
#define GE_T_WEIGHT_NORMAL_CLK 3.0     /* -001 w8-4-p16-n8, w8-8-p16-n8-uv16: per weight more with a normal (fit) */
#define GE_T_LIGHT_CLK         11.0    /* -001 c-lights0 to spot-spec4: a lit vertex (fit) */
#define GE_T_LIGHT_DIR_CLK     0.59    /* -001 c-lights1 to c-lights4: per directional light */
#define GE_T_LIGHT_DIR_SPEC_CLK 1.38   /* -001 dir-spec1, dir-spec4: per directional light with specular */
#define GE_T_LIGHT_POINT_CLK   11.06   /* -001 point1 to spot4: per point or spot light */
#define GE_T_LIGHT_POINT_SPEC_CLK 19.1 /* -001 spot-spec4: per spot light with specular */

/* One Bezier or spline section.  PSP-GE-TIME-001 bez-*, spl-*, 2026-12-28. */
#define GE_T_PATCH_CLK         72.0    /* a section (fit to division 4 and up) */
#define GE_T_PATCH_POINT_CLK   9.65    /* per point of its grid, (division + 1) squared (fit) */
#define GE_T_PATCH_BYTE_CLK    0.51    /* per byte of a point beyond its position: GE_T_VTX_BYTE_CLK, fits bez-4x4-4-uvc */
#define GE_T_PATCH_MIN_CLK     223.0   /* bez-4x4-1, bez-4x4-2 less their 3 words: no section costs less */

/* One row of pixels.  A block is 64 bytes of the colour or the depth buffer: PSP-GE-TIME-002 and -004,
 * 2026-12-28, cost 1 + 0.254 w while a row touches one or two of them, and jump with the third.  The
 * block is a fit: it explains the widths, and why some 16-bit widths cost more than others. */
#define GE_T_ROW_CLK           1.0     /* -004 w4-* to w32-*, 2026-12-28: a row (fit) */
#define GE_T_ROW_PX_CLK        0.254   /* the same cells and z-w16-8888: per pixel, all four formats alike (fit) */
#define GE_T_ROW_MIN_CLK       2.0     /* -002 spr-2x16, -004 w4-*: no row costs less */
#define GE_T_ROW_3_8888_CLK    17.1    /* -004 w33-8888 to w48-8888: more at 3 blocks, 32 bits (fit) */
#define GE_T_ROW_3_16BIT_CLK   14.0    /* -004 w47-565 to w63-565: more at 3 blocks, 16 bits (fit) */
#define GE_T_ROW_BLOCK_CLK     4.05    /* -004 w60-8888 to w96-8888, -002 spr-80x16 to spr-480x128: per block from 4 on (fit) */
#define GE_T_ROW_BLOCKS_CLK    (-1.9)  /* the same cells (fit) */
#define GE_T_ROW_ODD_CLK       2.7     /* -004 w63-8888, -002 spr-80x16: more with an odd number of blocks, 32 bits (fit) */
#define GE_T_ROW_PART_CLK      1.4     /* -004 w56-8888 to w63-8888: more per end inside a block, at 4 blocks (fit) */
#define GE_T_ROW_Z_3_CLK       12.4    /* -004 z-w32-8888, 2026-12-28: more at 3 blocks of colour and depth */
#define GE_T_ROW_Z_BLOCK_CLK   4.8     /* -004 z-w48-8888, z-w64-8888, z-test-8888: per block from 5 on (fit) */
#define GE_T_ROW_Z_BLOCKS_CLK  2.75    /* the same cells (fit) */
#define GE_T_ROW_Z_16BIT_CLK   0.6     /* -004 z-w48-565, z-w64-565: more with depth on a 16-bit target, from 2 colour blocks on */
#define GE_T_SPRITE_2_CLK      26.2    /* -002 spr-32x2, 2026-12-28: no sprite across two blocks costs less (one cell) */
#define GE_T_TRI_CLK           (-2.5)  /* -002 tris-2x16 to tris-16x16, 2026-12-28: a triangle inside one block against its rows (fit) */

/* One line.  PSP-GE-TIME-002 line-*, lines-*, 2026-12-28. */
#define GE_T_LINE_ROW_CLK      2.06    /* line-0x8 to line-32x128: a row of a line that is not flat (fit) */
#define GE_T_LINE_CLK          (-1.4)  /* the same cells (fit) */
#define GE_T_LINE_STRIP_ROW_CLK 1.86   /* lines-32x32: a row of a strip's segment */
#define GE_T_LINE_STRIP_MIN_CLK 9.1    /* lines-8x0: no segment of a strip costs less */

/* One line of the texture cache: 16 bytes of each of 8 rows (PSP-GE-TEXCACHE-002, 2026-12-26).
 * PSP-GE-TIME-003, 2026-12-28, with T11 and s3 of PSP-GE-TIMING-001, 2026-10-27. */
#define GE_T_TEX_LINE_CLK      162.0   /* c-8888-64 to 8888-512-x4: loading a line of a linear texture (fit) */
#define GE_T_TEX_STRIDE_CLK    8.5     /* the same cells: more per 256 bytes of its stride (fit) */
#define GE_T_TEX_LINE_SWZ_CLK  50.0    /* *s-* cells: a line of a swizzled texture, of every stride (fit) */
#define GE_T_TEX_LINE_DXT_CLK  61.0    /* PSP-GE-TIMING-001 T11 and s3 dxt1, 2026-10-27: 4 x 8 texels of DXT1 (fit) */
#define GE_T_TEX_FIRST_CLK     32.0    /* PSP-GE-TIME-005 sw-none-8888, sw-flush-*, sw-tex-*, 2026-12-28: more per line ... */
#define GE_T_TEX_FIRST_LINES   8       /* ... for the lines those 16 x 16 sprites load: 2 of CLUT8, 8 of 8888 */
/* The cache: two halves, for even and odd groups of 8 texel rows, each keeping the lines read last.
 * A fit to the times: 36 to 44 lines a half fit within 9 %, 32 and 48 are 13 and 16 % off.  PSP-GE-TEXCACHE-002 leaves the
 * real size and order open, and this is not the count of SR_GPU_STATS=2 below, which takes the most it can hold. */
#define GE_TEX_TIME_HALVES     2
#define GE_TEX_TIME_LINES      40

/* Palette loads, command word included, for 1, 2, 4, 8, 16 and 32 blocks of 32 bytes.
 * PSP-GE-TIME-005 clut32-*, clut16-*, 2026-12-28. */
static const double s_ge_clut_load_clk[6] = { 65.0, 61.0, 72.0, 89.0, 136.0, 201.0 };
#define GE_T_CLUT_ADDR_CLK     20.0    /* PSP-GE-TIMING-001 T13, 2026-10-27, against clut32-2 and clut32-32: more for a load whose address
                                        * was written since the last one (19 and 22; fit across two runs) */

/* No host runs a list this long.  In nanoseconds it still fits 64 bits at every bus clock a PSP has, so what
 * hle_ge.c and ge_thread.c add to their timeline can't wrap. */
#define GE_T_RUN_MAX_CLK       0x1p50

static int s_ge_timing_model;          /* ge_timing_set_enabled(); 0 skips every charge */
static double s_ge_run_clk;            /* GE clocks of the current ge_run_list call */
static unsigned long s_ge_run_tail_words; /* FINISH and the terminating END: part of GE_T_LIST_CLK */
static double s_ge_prim_vtx_share;     /* vertex clocks of one primitive of the current PRIM or patch */
static double s_ge_prim_setup_clk;     /* the PRIM's set-up, until its first primitive */
static double s_ge_prim_lead_clk;      /* how far the vertex work is ahead of the pixel work */
static int s_ge_prim_line_strip;       /* the current PRIM is a line strip */
static int s_ge_clut_addr_new;         /* the palette's address was written since the last load */
/* The lines the modelled cache holds, in each half the one read last first: the guest address of a line's first byte,
 * plus 1 (0: empty).  It outlives a list, as the PSP's does, and only a TEXFLUSH empties it. */
static uint32_t s_ge_tex_time_lines[GE_TEX_TIME_HALVES][GE_TEX_TIME_LINES];
unsigned long g_ge_list_commands = 0;  /* command words fetched by the current ge_run_list call */

static void ge_time_tex_flush(void) { memset(s_ge_tex_time_lines, 0, sizeof s_ge_tex_time_lines); }

void ge_timing_set_enabled(int on) {
    if (s_ge_timing_model != (on != 0)) {
        ge_time_tex_flush();
        s_ge_clut_addr_new = 0;
    }
    s_ge_timing_model = on != 0;
}
double ge_timing_list_clk(void) { return GE_T_LIST_CLK; }
double ge_timing_run_clk(void) {
    unsigned long words = g_ge_list_commands > s_ge_run_tail_words
                              ? g_ge_list_commands - s_ge_run_tail_words : 0ul;
    return fmin(s_ge_run_clk + (double)words * GE_T_WORD_CLK, GE_T_RUN_MAX_CLK);
}

/* The lights' work on one vertex. */
static double ge_time_light_clk(void) {
    double c = GE_T_LIGHT_CLK;
    for (int i = 0; i < 4; i++) {
        if (!ge.light_on[i]) continue;
        const uint32_t type = ge.light_type[i] >> 8 & 3u, comp = ge.light_type[i] & 3u;
        /* A powered diffuse light costs the plain one (dir-pow4).  UNMEASURED_NEAREST: component 3 as the plain
         * one, type 3 as a spot light, a powered point or spot light as a plain one, and a point light with specular as a
         * spot light with it.  UNMEASURED_NEAREST: lights of different kinds as the sum of their own costs. */
        if (type == 0u) c += comp == 1u ? GE_T_LIGHT_DIR_SPEC_CLK : GE_T_LIGHT_DIR_CLK;
        else            c += comp == 1u ? GE_T_LIGHT_POINT_SPEC_CLK : GE_T_LIGHT_POINT_CLK;
    }
    return c;
}

/* Vertex work of one submitted vertex in the current state: the longest of reading it, skinning
 * it and lighting it.  Through and transform mode cost the same by the format. */
static double ge_time_vertex_clk(const VFmt *vf, int idxfmt) {
    static const double index_bytes[4] = { 0.0, 1.0, 2.0, 4.0 };
    double c;
    if (idxfmt) {
        /* UNMEASURED_NEAREST: indexed vertices of more than 16 bytes, morphed ones and those of
         * through mode on the line through the eight cells of 3 to 16 bytes. */
        c = GE_T_IDX_CLK + GE_T_IDX_BYTE_CLK * index_bytes[idxfmt & 3] + GE_T_IDX_VTX_BYTE_CLK * vf->stride;
    } else {
        c = vf->stride == 3 ? GE_T_VTX_BYTES3_CLK : vf->stride == 10 ? GE_T_VTX_BYTES10_CLK
                                                                     : GE_T_VTX_BYTE_CLK * vf->stride;
        if (c < GE_T_VTX_MIN_CLK) c = GE_T_VTX_MIN_CLK;
        /* UNMEASURED_NEAREST: 3 to 8 targets of short vertices, per target, as 2 of them. */
        if (vf->morph_n > 1 && c < GE_T_VTX_MORPH_CLK * vf->morph_n) c = GE_T_VTX_MORPH_CLK * vf->morph_n;
    }
    if (vf->through) return c;
    /* UNMEASURED_NEAREST: an indexed vertex that is skinned or lit, and one that is both, as the longest of the
     * steps, which is what every cell with reading and one more step shows. */
    if (vf->w_n)
        c = fmax(c, GE_T_WEIGHT_CLK + vf->w_n * (GE_T_WEIGHT_EACH_CLK + (vf->nrm_fmt ? GE_T_WEIGHT_NORMAL_CLK : 0.0)));
    if (ge.lighting_enable) c = fmax(c, ge_time_light_clk());
    return c;
}

/* Primitives a PRIM of `count` vertices draws, for the per-primitive vertex share. */
static unsigned long ge_time_prim_count(int type, int count) {
    switch (type) {
        case 0: return (unsigned long)count;                        /* points */
        case 1: case 6: return (unsigned long)(count / 2);          /* lines, sprites */
        case 2: return count > 1 ? (unsigned long)(count - 1) : 0ul; /* line strip */
        case 3: return (unsigned long)(count / 3);                  /* triangles */
        case 4: case 5: return count > 2 ? (unsigned long)(count - 2) : 0ul; /* strip, fan */
        default: return 0ul;
    }
}

/* Vertex references a PRIM's primitives make, before any reuse: each primitive's own vertices
 * (1 for a point, 2 for a line or sprite, 3 for a triangle). The profiler's use counts and the
 * TNL offload derive from ge_time_prim_count through this, so all count the same primitives. */
static uint64_t ge_prim_vertex_refs(int type, int count) {
    static const unsigned char per_prim[8] = {1u, 2u, 2u, 3u, 3u, 3u, 2u, 0u};
    return (uint64_t)ge_time_prim_count(type, count) * per_prim[type & 7];
}

/* A PRIM is about to run: charge its set-up and vertex work, and set the share that overlaps each
 * primitive's pixel work. */
static void ge_time_prim_begin(uint32_t op) {
    VFmt vf; decode_vtype(ge.vtype, &vf);
    const int type = (int)((op >> 16) & 7u), count = (int)(op & 0xFFFFu);
    const double vtx = ge_time_vertex_clk(&vf, (int)((ge.vtype >> 11) & 3)) * (double)count;
    const unsigned long prims = ge_time_prim_count(type, count);
    s_ge_run_clk += GE_T_PRIM_CLK + vtx;
    s_ge_prim_vtx_share = prims ? vtx / (double)prims : 0.0;
    /* PSP-GE-TIME-005 sw-none-t8, 2026-12-28: a PRIM of one 16 x 16 sprite costs the sprite's pixels alone. */
    s_ge_prim_setup_clk = GE_T_PRIM_CLK;
    s_ge_prim_line_strip = type == 2;
}

/* A patch of `sections` sections is about to be drawn, each as a grid of tu x tv tiles: charge its
 * sections, whose work overlaps the pixel work of the tiles' primitives (kind 0: two triangles a tile, 1: three
 * lines, else points). */
static void ge_time_patch(const VFmt *vf, int sections, int tu, int tv, int kind) {
    /* UNMEASURED_NEAREST: a normal as bytes read, as the uv and colour of bez-4x4-4-uvc; 8- and 16-bit attributes as
     * float ones; unequal divisions by their points; weights, lights, a made normal and made texture coordinates as
     * nothing; and patches of lines or points as patches of triangles. */
    const double more = (vf->tc_fmt ? 8.0 : 0.0) + (vf->col_fmt ? 4.0 : 0.0) + (vf->nrm_fmt ? 12.0 : 0.0);
    const double points = (double)(tu + 1) * (double)(tv + 1);
    const double section = GE_T_PATCH_CLK + points * (GE_T_PATCH_POINT_CLK + GE_T_PATCH_BYTE_CLK * more);
    const double clk = (double)sections * fmax(section, GE_T_PATCH_MIN_CLK);
    const double tiles = (double)sections * (double)tu * (double)tv;
    s_ge_run_clk += clk;
    /* bez-4x4-1 to -16: the pixels of a patch of 30 x 16 cost nothing more.  UNMEASURED_NEAREST: a larger patch,
     * whose tiles' pixels cost more than their share, as the primitives of a PRIM. */
    s_ge_prim_vtx_share = clk / (kind == 0 ? 2.0 * tiles : kind == 1 ? 3.0 * tiles : (double)sections * points);
    s_ge_prim_setup_clk = 0.0;
    s_ge_prim_line_strip = 0;
}

static void ge_time_prim_end(void) { s_ge_prim_vtx_share = s_ge_prim_setup_clk = 0.0; s_ge_prim_line_strip = 0; }

/* One primitive's pixel work: only what exceeds its overlapping vertex share costs time.  While the pixels take longer, the
 * vertex work runs ahead, and a primitive with few pixels behind them takes back what it is ahead: of the lines of
 * line-32x0 every fourth costs less than its vertices, and the PSP takes the pixels' time for all of them.
 * UNMEASURED_NEAREST: how far ahead it gets; line-32x0 needs more than 48 clocks, and no cell sets an upper end. */
static void ge_time_raster(double clk) {
    const double over = clk - (s_ge_prim_vtx_share + s_ge_prim_setup_clk);
    s_ge_prim_setup_clk = 0.0;
    const double charged = fmax(over, -s_ge_prim_lead_clk);
    s_ge_run_clk += charged;
    s_ge_prim_lead_clk = fmin(s_ge_prim_lead_clk + charged, GE_T_LEAD_CLK);
}

/* The 64-byte blocks that `w` pixels of `bytes` each touch from column `x` of a buffer at `base`. */
static int ge_time_blocks(uint32_t base, int x, int w, int bytes) {
    const int first = (int)(base & 63u) + x * bytes;
    return (first + w * bytes - 1) / 64 - first / 64 + 1;
}

/* Fill work of one row of `w` pixels from column `x` in the current state.  Blending, alpha,
 * colour and stencil tests, dither, fog, logic operations, masks and antialiasing add nothing (PSP-GE-TIME-004, 2026-12-28,
 * on 8888 and 5650), a clear of colour or alpha costs the plain fill, and a clear of depth what
 * a depth test does, passed, failed or written.
 * UNMEASURED_NEAREST: those states on 5551 and 4444 as on 5650. */
static double ge_time_row_clk(int x, int w) {
    if (w <= 0) return 0.0;
    const int wide = (ge.fbfmt & 3u) == 3u, bytes = wide ? 4 : 2;
    const int depth = ge.clear ? (ge.clear_mode & 0x400u) != 0 : ge.ztest_enable != 0;
    const uint32_t base = ge_fb_addr();
    const double row = fmax(GE_T_ROW_CLK + GE_T_ROW_PX_CLK * w, GE_T_ROW_MIN_CLK);
    const int n = ge_time_blocks(base, x, w, bytes);
    if (wide && depth) {
        /* UNMEASURED_NEAREST: a narrow row whose colour lies across two blocks, 3 with its depth, as the
         * 32 pixels of z-w32-8888, which touch as many. */
        const int all = n + ge_time_blocks(ge.zbp, x, w, 2);
        if (all <= 2) return row;
        if (all == 3) return row + GE_T_ROW_Z_3_CLK;
        /* 4 blocks: interpolated, half-way between the cells with 3 and with 5 (no cell has 4 alone). */
        if (all == 4) return row + 0.5 * (GE_T_ROW_Z_3_CLK + 5.0 * GE_T_ROW_Z_BLOCK_CLK + GE_T_ROW_Z_BLOCKS_CLK);
        return row + GE_T_ROW_Z_BLOCK_CLK * all + GE_T_ROW_Z_BLOCKS_CLK;
    }
    double more = 0.0;
    if (n == 3) {
        more = wide ? GE_T_ROW_3_8888_CLK : GE_T_ROW_3_16BIT_CLK;
    } else if (n > 3) {
        /* An odd number of blocks costs the next even one.  16 bits: w96-565 and w63-565 have 4 blocks;
         * UNMEASURED_NEAREST: more than 4 as on 8888, without what an odd number adds there. */
        more = GE_T_ROW_BLOCK_CLK * (n + (n & 1)) + GE_T_ROW_BLOCKS_CLK;
        if (wide && (n & 1)) more += GE_T_ROW_ODD_CLK;
        if (wide && n == 4) {
            const int first = (int)(base & 63u) + x * bytes;
            more += GE_T_ROW_PART_CLK * ((first % 64 != 0) + ((first + w * bytes) % 64 != 0));
        }
    }
    if (depth && n >= 2) more += GE_T_ROW_Z_16BIT_CLK;
    return row + more;
}

/* One texture level as the time model reads it. */
typedef struct GeTimeTex {
    uint32_t base;        /* its first byte */
    uint32_t group;       /* bytes from one group of 8 texel rows to the next */
    uint32_t step;        /* bytes from one line of a group to the next */
    int w, h;             /* its size in texels */
    int across;           /* texels of a row in one line */
    double su, sv;        /* its texels per texel of level 0 */
    double line_clk;      /* loading one line */
    double first_clk;     /* more for the first lines of a primitive */
    double half;          /* 0.5 with linear filtering, which reads the texels on both sides of the point; else 0 */
} GeTimeTex;

static GeTimeTex ge_time_tex_level(uint32_t level, int linear) {
    static const uint8_t bits_of[16] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8, 8, 8, 8, 8, 8 };
    const TexLevel l = tex_level(level);
    const uint32_t fmt = ge.tex_fmt & 15u, bits = bits_of[fmt];
    const uint32_t stride = ge_tex_row_bytes(l.bufw ? l.bufw : (uint32_t)l.w, bits);
    GeTimeTex t = {0};
    t.base = SR_PHYS(l.addr);
    t.w = l.w > 0 ? l.w : 1;
    t.h = l.h > 0 ? l.h : 1;
    t.su = ge.tex_w > 0 ? (double)t.w / ge.tex_w : 1.0;
    t.sv = ge.tex_h > 0 ? (double)t.h / ge.tex_h : 1.0;
    t.half = linear ? 0.5 : 0.0;
    if (fmt >= 8u) {
        /* Kept unpacked, 4 x 8 texels a line: two blocks of 4 x 4, one below the other.
         * UNMEASURED_NEAREST: DXT3 and DXT5 as DXT1. */
        t.across = 4;
        t.step = bits * 2u;
        t.group = stride * 8u;
        t.line_clk = GE_T_TEX_LINE_DXT_CLK;
        return t;
    }
    t.across = (int)(128u / bits);
    t.group = stride * 8u;
    if (ge.tex_swizzle) {
        /* UNMEASURED_NEAREST: the first lines of a small primitive as the others (sw-* are linear textures). */
        t.step = 128u;
        t.line_clk = GE_T_TEX_LINE_SWZ_CLK;
    } else {
        /* UNMEASURED_NEAREST: a stride over 2048 bytes as 2048. */
        t.step = 16u;
        t.line_clk = GE_T_TEX_LINE_CLK + GE_T_TEX_STRIDE_CLK * (double)(stride < 2048u ? stride : 2048u) / 256.0;
        t.first_clk = GE_T_TEX_FIRST_CLK;
    }
    return t;
}

/* The levels and the filter a span reads whose footprint is `rho` texels a pixel (the larger axis), by the same
 * rules the sampler takes them from (shade): returns how many levels, 1 or 2.  `q` is the span's 1/w.
 * At one texel a pixel the magnifying filter counts (PSP-GE-TIME-003 8888-512-mag, -min, 2026-12-28).
 * UNMEASURED_NEAREST: the minifying filter below that size; mip levels, each as a texture of its size, and both levels
 * of a blend; a texture in eDRAM as one in main RAM. */
static int ge_time_tex_pick(GeTimeTex t[2], double rho, float q) {
    uint32_t level = 0u;
    int frac = 0, minify = rho > 1.0;
    if (ge_tex_mip_active(&ge)) {
        const int detail16 = tex_detail16(ge_lod_log16((float)rho), q);
        ge_tex_level_pick(detail16, ge.tex_filter, ge.tex_max_level, &level, &frac);
        minify = detail16 > 0;
    }
    const int linear = (ge.tex_filter & (minify ? 1u : 0x100u)) != 0u;
    t[0] = ge_time_tex_level(level, linear);
    if (!frac) return 1;
    t[1] = ge_time_tex_level(level + 1u, linear);
    return 2;
}

static int ge_time_textured(void) { return ge.tex_enable && !ge.clear && ge.tex_addr; }

/* The texel `c` of an axis of `size` texels, wrapped or clamped into it. */
static int ge_time_texel(double c, int size, int clamp) {
    c = floor(c);
    if (clamp) return c < 0.0 ? 0 : c >= (double)size ? size - 1 : (int)c;
    c -= floor(c / size) * size;
    return c < 0.0 ? 0 : c >= (double)size ? size - 1 : (int)c;
}

/* Read one line of the modelled cache: 1 when it has to be loaded.  The line read longest ago makes way. */
static int ge_time_tex_read(uint32_t key, unsigned half) {
    uint32_t *line = s_ge_tex_time_lines[half];
    int i = 0;
    while (i < GE_TEX_TIME_LINES - 1 && line[i] != key) i++;
    const int load = line[i] != key;
    memmove(line + 1, line, (size_t)i * sizeof *line);
    line[0] = key;
    return load;
}

/* Texture work of one row of `px` pixels: the lines it has to load, one after the other and on top of the fill.
 * `from` and `to` are u, v and their divisor at the centres of its first and last pixel.  `loaded`: the lines this
 * primitive has loaded so far.  The row is walked in even steps, one for each line it crosses, two where w changes along it, and no more
 * than one a pixel. */
static double ge_time_tex_row(const GeTimeTex *t, const double from[3], const double to[3], int px, int *loaded) {
    if (!(from[2] > 0.0) || !(to[2] > 0.0)) return 0.0;
    const double u0 = from[0] / from[2] * t->su, u1 = to[0] / to[2] * t->su;
    const double v0 = from[1] / from[2] * t->sv, v1 = to[1] / to[2] * t->sv;
    if (!(fabs(u0) < 1e9 && fabs(u1) < 1e9 && fabs(v0) < 1e9 && fabs(v1) < 1e9)) return 0.0;
    double lines = fabs(floor(u1 / t->across) - floor(u0 / t->across)) + fabs(floor(v1 / 8.0) - floor(v0 / 8.0)) + 1.0;
    if (from[2] != to[2]) lines = 2.0 * lines - 1.0;
    const int n = lines < (double)px ? (int)lines : px;
    double clk = 0.0;
    for (int i = 0; i < n; i++) {
        const double f = n > 1 ? (double)i / (n - 1) : 0.0;
        const double d = from[2] + f * (to[2] - from[2]);
        const double u = (from[0] + f * (to[0] - from[0])) / d * t->su, v = (from[1] + f * (to[1] - from[1])) / d * t->sv;
        const int ca = ge_time_texel(u - t->half, t->w, (int)(ge.tex_wrap & 1u)) / t->across;
        const int cb = ge_time_texel(u + t->half, t->w, (int)(ge.tex_wrap & 1u)) / t->across;
        const int ga = ge_time_texel(v - t->half, t->h, (int)(ge.tex_wrap >> 8 & 1u)) / 8;
        const int gb = ge_time_texel(v + t->half, t->h, (int)(ge.tex_wrap >> 8 & 1u)) / 8;
        for (int k = 0; k < 4; k++) {
            if ((k & 1 && cb == ca) || (k & 2 && gb == ga)) continue;
            const uint32_t c = (uint32_t)(k & 1 ? cb : ca), g = (uint32_t)(k & 2 ? gb : ga);
            if (!ge_time_tex_read((t->base + g * t->group + c * t->step) | 1u, g & 1u)) continue;
            clk += t->line_clk + (*loaded < GE_T_TEX_FIRST_LINES ? t->first_clk : 0.0);
            ++*loaded;
        }
    }
    return clk;
}

/* The scissor rectangle the rasteriser clips to, as inclusive pixel bounds. */
static void ge_time_scissor(int *x1, int *y1, int *x2, int *y2) {
    *x1 = ge.scis_x1 > 0 ? (int)ge.scis_x1 : 0;
    *y1 = ge.scis_y1 > 0 ? (int)ge.scis_y1 : 0;
    const int last = raster_columns() - 1;
    *x2 = (int)ge.scis_x2 < last ? (int)ge.scis_x2 : last;
    *y2 = ge.scis_y2 < 271 ? (int)ge.scis_y2 : 271;
}

/* A sprite: the rows it covers inside the scissor, all of one width (T5: its height makes no difference). */
static void ge_time_sprite(const Vtx *p0, const Vtx *p1, int persp) {
    const GeSprite s = ge_sprite_prepare(p0, p1, persp);
    int cx1, cy1, cx2, cy2;
    ge_time_scissor(&cx1, &cy1, &cx2, &cy2);
    const int xa = s.x.first > cx1 ? s.x.first : cx1, xb = s.x.end < cx2 + 1 ? s.x.end : cx2 + 1;
    const int ya = s.y.first > cy1 ? s.y.first : cy1, yb = s.y.end < cy2 + 1 ? s.y.end : cy2 + 1;
    if (xa >= xb || ya >= yb) { ge_time_raster(0.0); return; }
    double clk = (double)(yb - ya) * ge_time_row_clk(xa, xb - xa);
    /* UNMEASURED_NEAREST: sprites of one or two rows and less than 32 pixels that lie across two blocks, as the 32 x 2 one. */
    if (ge_time_blocks(ge_fb_addr(), xa, xb - xa, (ge.fbfmt & 3u) == 3u ? 4 : 2) == 2) clk = fmax(clk, GE_T_SPRITE_2_CLK);
    if (ge_time_textured()) {
        /* Across (a) and down (b) the sprite; a turned one runs along v and then along u. */
        const double da = ge_sprite_slope(s.x, persp), db = ge_sprite_slope(s.y, persp);
        const double a0 = ge_sprite_start(s.x, persp, da), b0 = ge_sprite_start(s.y, persp, db);
        GeTimeTex tex[2];
        const int levels = ge_time_tex_pick(tex, fmax(fabs(da), fabs(db)), persp ? p1->rw : 1.0f);
        const int along = s.turned ? 1 : 0;
        int loaded = 0;
        for (int l = 0; l < levels; l++) {
            const double scale = tex[l].sv;
            double was_lo = 0.0, was_hi = 0.0, was_clk = 1.0;
            for (int y = ya; y < yb; y++) {
                double from[3], to[3];
                const double b = b0 + (double)(y - s.y.first) * db;
                from[along] = a0 + (double)(xa - s.x.first) * da;
                to[along] = a0 + (double)(xb - 1 - s.x.first) * da;
                from[1 - along] = to[1 - along] = b;
                from[2] = to[2] = 1.0;
                /* A row that reads the same lines as the one above, which found them all, finds them too. */
                const double lo = floor((b * scale - tex[l].half) / 8.0), hi = floor((b * scale + tex[l].half) / 8.0);
                if (!s.turned && was_clk == 0.0 && lo == was_lo && hi == was_hi) continue;
                was_lo = lo;
                was_hi = hi;
                was_clk = ge_time_tex_row(&tex[l], from, to, xb - xa, &loaded);
                clk += was_clk;
            }
        }
    }
    ge_time_raster(clk);
}

/* A value given at a triangle's three corners: at (x, y), and its change per pixel. */
typedef struct { double at, dx, dy; } GeTimePlane;
static GeTimePlane ge_time_plane(const Vtx *A, const Vtx *B, const Vtx *C, double area, double a, double b, double c) {
    const double ax = (double)A->x - C->x, ay = (double)A->y - C->y, bx = (double)B->x - C->x, by = (double)B->y - C->y;
    GeTimePlane p = { c, ((a - c) * by - (b - c) * ay) / area, ((b - c) * ax - (a - c) * bx) / area };
    p.at -= p.dx * C->x + p.dy * C->y;
    return p;
}
static double ge_time_plane_at(const GeTimePlane *p, double x, double y) { return p->at + p->dx * x + p->dy * y; }

/* A triangle: each row it covers inside the scissor, as a sprite's row of that place and width, a little less for the
 * whole where all lie in one block (PSP-GE-TIME-002 tris-*: the 16 tiles within 5 %; why is open).
 * UNMEASURED_NEAREST: triangles that are not right-angled. */
static void ge_time_tri(const Vtx *A, const Vtx *B, const Vtx *C, int persp) {
    double area = (double)(B->x - A->x) * (C->y - A->y) - (double)(C->x - A->x) * (B->y - A->y);
    if (area == 0.0) return;
    if (ge.cull_enable && !ge.clear && area < 0.0) return;   /* culled, as raster_tri culls */
    int cx1, cy1, cx2, cy2;
    ge_time_scissor(&cx1, &cy1, &cx2, &cy2);
    const float top = fmaxf(floorf(fminf(A->y, fminf(B->y, C->y))), (float)cy1);
    const float bottom = fminf(ceilf(fmaxf(A->y, fmaxf(B->y, C->y))), (float)cy2);
    if (!(top <= bottom)) { ge_time_raster(0.0); return; }
    const Vtx *v[3] = { A, B, C };
    const int textured = ge_time_textured();
    GeTimePlane u = {0}, t = {0}, d = { 1.0, 0.0, 0.0 }, q = { 1.0, 0.0, 0.0 };
    if (textured) {
        u = ge_time_plane(A, B, C, area, A->u, B->u, C->u);
        t = ge_time_plane(A, B, C, area, A->v, B->v, C->v);
        if (persp) d = q = ge_time_plane(A, B, C, area, A->rw, B->rw, C->rw);
        if (persp && C->proj) d = ge_time_plane(A, B, C, area, A->rq, B->rq, C->rq);
    }
    const double grow = fmax(fmax(fabs(u.dx), fabs(u.dy)), fmax(fabs(t.dx), fabs(t.dy)));
    int loaded = 0, left = INT_MAX, right = 0;
    double clk = 0.0;
    for (int y = (int)top; (float)y <= bottom; y++) {
        double yc = (double)y + 0.5, xl = 1e30, xr = -1e30;
        for (int e = 0; e < 3; e++) {
            const Vtx *p = v[e], *n = v[(e + 1) % 3];
            if ((p->y <= yc) == (n->y <= yc)) continue;   /* this edge does not cross the row */
            double x = p->x + (yc - p->y) * (n->x - p->x) / (n->y - p->y);
            if (x < xl) xl = x;
            if (x > xr) xr = x;
        }
        if (xl > xr) continue;
        /* pixel centres in [xl, xr) */
        const double x0 = fmax(ceil(xl - 0.5), (double)cx1), x1 = fmin(ceil(xr - 0.5), (double)cx2 + 1.0);
        if (x1 <= x0) continue;
        const int px = (int)(x1 - x0);
        clk += ge_time_row_clk((int)x0, px);
        if ((int)x0 < left) left = (int)x0;
        if ((int)x1 > right) right = (int)x1;
        if (!textured) continue;
        /* The size of a texel comes from the middle of the row (raster_tri takes it from a pixel near each). */
        const double mid = 0.5 * (x0 + x1), dm = ge_time_plane_at(&d, mid, yc);
        if (!(dm > 0.0)) continue;
        GeTimeTex tex[2];
        const int levels = ge_time_tex_pick(tex, grow / dm, (float)ge_time_plane_at(&q, mid, yc));
        const double from[3] = { ge_time_plane_at(&u, x0 + 0.5, yc), ge_time_plane_at(&t, x0 + 0.5, yc), ge_time_plane_at(&d, x0 + 0.5, yc) };
        const double to[3] = { ge_time_plane_at(&u, x1 - 0.5, yc), ge_time_plane_at(&t, x1 - 0.5, yc), ge_time_plane_at(&d, x1 - 0.5, yc) };
        for (int l = 0; l < levels; l++) clk += ge_time_tex_row(&tex[l], from, to, px, &loaded);
    }
    if (left < right && ge_time_blocks(ge_fb_addr(), left, right - left, (ge.fbfmt & 3u) == 3u ? 4 : 2) == 1) clk += GE_T_TRI_CLK;
    ge_time_raster(clk);
}

/* A line: a flat one as one row of its pixels without the last, any other as the rows it crosses, each of the same
 * number of pixels.  UNMEASURED_NEAREST: a textured line or point as a plain one; a smoothed line as a plain one (aa-* are
 * sprites). */
static void ge_time_line(const Vtx *A, const Vtx *B) {
    int cx1, cy1, cx2, cy2;
    ge_time_scissor(&cx1, &cy1, &cx2, &cy2);
    if (cx1 > cx2 || cy1 > cy2) { ge_time_raster(0.0); return; }
    /* The part inside the scissor: PSP time outside it is unmeasured, and charged as none. */
    const double at[2] = { A->x, A->y }, by[2] = { (double)B->x - A->x, (double)B->y - A->y };
    const double lo[2] = { cx1, cy1 }, hi[2] = { cx2 + 1.0, cy2 + 1.0 };
    double t0 = 0.0, t1 = 1.0;
    for (int i = 0; i < 2; i++) {
        if (by[i] == 0.0) {
            if (at[i] < lo[i] || at[i] >= hi[i]) t1 = -1.0;
            continue;
        }
        const double a = (lo[i] - at[i]) / by[i], b = (hi[i] - at[i]) / by[i];
        t0 = fmax(t0, fmin(a, b));
        t1 = fmin(t1, fmax(a, b));
    }
    if (t0 > t1) { ge_time_raster(0.0); return; }
    /* Held inside the scissor, as the rounding of a far end's share, or an end that is no number, may not be. */
    const int dx = (int)fmin(fabs(by[0]) * (t1 - t0), hi[0] - lo[0]), dy = (int)fmin(fabs(by[1]) * (t1 - t0), hi[1] - lo[1]);
    const int left = (int)fmin(fmax(at[0] + by[0] * (by[0] < 0.0 ? t1 : t0), lo[0]), hi[0]);
    double clk;
    if (dy == 0) {
        clk = ge_time_row_clk(left, dx > 0 ? dx : 1);
    } else {
        const int rows = dy + 1, run = (dx + rows) / rows;
        clk = s_ge_prim_line_strip ? 0.0 : GE_T_LINE_CLK;
        /* A strip's segment leaves its last pixel, and so that row, to the next one. */
        for (int r = 0; r < (s_ge_prim_line_strip ? dy : rows); r++) {
            const double row = ge_time_row_clk(left + r * run, run);
            clk += s_ge_prim_line_strip && row <= GE_T_ROW_MIN_CLK ? GE_T_LINE_STRIP_ROW_CLK : fmax(row, GE_T_LINE_ROW_CLK);
        }
    }
    if (s_ge_prim_line_strip) clk = fmax(clk, GE_T_LINE_STRIP_MIN_CLK);
    ge_time_raster(clk);
}

/* A point costs its vertex: PSP-GE-TIME-002 point, point-pf, 2026-12-28. */
static void ge_time_point(const Vtx *A) {
    ge_time_raster(ge_time_row_clk(A->x > 0.0f && A->x < 1024.0f ? (int)A->x : 0, 1));
}

/* A palette load of `bytes`.  It costs by its blocks of 32 bytes, whatever their entries; between the
 * measured numbers of blocks this interpolates. */
static void ge_time_clut_load(uint32_t bytes) {
    const double blocks = (double)(bytes / 32u);
    if (blocks < 1.0) return;
    int i = 0;
    while (i < 4 && blocks > (double)(2u << i)) i++;
    const double at = (double)(1u << i), share = (blocks - at) / at;
    s_ge_run_clk += s_ge_clut_load_clk[i] + share * (s_ge_clut_load_clk[i + 1] - s_ge_clut_load_clk[i]) - GE_T_WORD_CLK;
    if (s_ge_clut_addr_new) s_ge_run_clk += GE_T_CLUT_ADDR_CLK;
    s_ge_clut_addr_new = 0;
}

/* A block transfer of `bytes` reading from `src` (T14).
 * UNMEASURED_NEAREST: a destination in main RAM as one in eDRAM (by source only). */
static void ge_time_transfer(uint32_t src, uint64_t bytes) {
    uint32_t phys = src & 0x1FFFFFFFu;
    int edram = phys >= 0x04000000u && phys < 0x04800000u;   /* 2 MiB eDRAM and its mirrors */
    s_ge_run_clk += (edram ? GE_T_XFER_EDRAM_CLK : GE_T_XFER_RAM_CLK) * (double)bytes;
}

/* ---- the PSP's texture cache, counted (SR_GPU_STATS=2, #5676, #3311) ------------------------
 * Neither renderer has the PSP's texture cache: a draw reads what memory holds. A PSP-3000 shows the texels it read
 * before until a TEXFLUSH, or until it read enough others (PSP-GE-TEXCACHE-001). These counts say how often a title
 * draws where the two could differ; no picture depends on them. The model: 128 lines of 16 bytes by 8 rows, the one read
 * longest ago leaves first. The probe's cells allow 12 to 16 KiB of lines; this takes 16, the most.
 * Each primitive counts as reading the whole box of its texture coordinates, scissored parts included, so the
 * counts are upper bounds: a title with no old texel here shows none on a PSP. A triangle reads less than its box,
 * so old texels that only triangles brought in are counted apart (`unsure`). Not in it: mip levels
 * other than the first, depth written over a texture, and the same bytes read with another width or format. */
#define TEXCACHE_LINES 128
typedef struct {
    uint32_t at, step;                     /* the line's first byte, and from one of its 8 rows to the next */
    uint64_t used;                         /* 0: empty */
    int vram, old;                         /* `old`: VRAM was written over since the line was read */
    int sure;                              /* a sprite read it: a triangle's box holds lines it may not have read */
    uint8_t bytes[128];                    /* main RAM's as they were read */
} TexcacheLine;
static TexcacheLine s_texcache[TEXCACHE_LINES];
static uint64_t s_texcache_clock;
static int s_texcache_on;                  /* s_texcache_vram, above: lines of VRAM held */
static GeTexcacheCounts s_texcache_n;
static int s_texcache_prim_held, s_texcache_prim_ram, s_texcache_prim_vram, s_texcache_prim_sure;

static void texcache_flush(void) {
    for (int i = 0; i < TEXCACHE_LINES; i++) s_texcache[i].used = 0;
    s_texcache_vram = 0;
}

/* Add the flags of the PRIM that ended, and start the next. */
static void texcache_prim(int textured) {
    s_texcache_n.held += s_texcache_prim_held != 0;
    s_texcache_n.old_ram += s_texcache_prim_ram != 0;
    s_texcache_n.old_vram += s_texcache_prim_vram != 0;
    s_texcache_n.unsure += (s_texcache_prim_ram || s_texcache_prim_vram) && !s_texcache_prim_sure;
    s_texcache_prim_held = s_texcache_prim_ram = s_texcache_prim_vram = s_texcache_prim_sure = 0;
    s_texcache_n.prims += textured != 0;
}

void ge_texcache_count_enable(int on) {
    s_texcache_on = on != 0;
    texcache_flush();
    s_texcache_prim_held = s_texcache_prim_ram = s_texcache_prim_vram = s_texcache_prim_sure = 0;
    memset(&s_texcache_n, 0, sizeof s_texcache_n);
}

void ge_texcache_counts(GeTexcacheCounts *out) {
    texcache_prim(0);
    *out = s_texcache_n;
}

/* Name the first few textures that a PSP would show old. */
static void texcache_name(int vram) {
    static uint32_t named[16];
    static unsigned n;
    for (unsigned i = 0; i < n; i++) if (named[i] == ge.tex_addr) return;
    if (n == sizeof named / sizeof named[0]) return;
    named[n++] = ge.tex_addr;
    fprintf(stderr, "GE texcache: the texture at 0x%08" PRIx32 " (%dx%d, format %" PRIu32 ") was %s and drawn with no TEXFLUSH: "
            "a PSP can show its old texels\n", ge.tex_addr, ge.tex_w, ge.tex_h, ge.tex_fmt,
            vram ? "drawn, copied or written over in VRAM" : "rewritten in main RAM");
}

/* The GE or the CPU wrote the box [x0, x1) x [y0, y1) of a picture at `base`: lines of VRAM in it are old from now on. */
static void texcache_written(uint32_t base, uint32_t row, uint32_t bpp, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    const uint64_t lo = base + (uint64_t)y0 * row + (uint64_t)x0 * bpp, hi = base + (uint64_t)(y1 - 1u) * row + (uint64_t)x1 * bpp;
    for (int i = 0; s_texcache_vram && row && i < TEXCACHE_LINES; i++) {
        TexcacheLine *l = &s_texcache[i];
        if (!l->used || !l->vram || l->old || l->at >= hi || l->at + 7ull * l->step + 16u <= lo) continue;
        for (uint32_t y = 0; y < 8u && !l->old; y++) {
            const uint64_t a = l->at + (uint64_t)y * l->step, b = a + 16u;
            if (a >= hi || b <= lo) continue;
            const uint64_t first = a > base ? (a - base) / row : 0u, last = (b - 1u - base) / row;
            for (uint64_t r = first < y0 ? y0 : first; r <= last && r < y1; r++)
                if (a < base + r * row + (uint64_t)x1 * bpp && b > base + r * row + (uint64_t)x0 * bpp) l->old = 1;
        }
    }
}

/* The primitive reads the line at `at`. */
static void texcache_read(uint32_t at, uint32_t step, int vram, int sure) {
    TexcacheLine *l = NULL, *oldest = &s_texcache[0];
    const uint8_t *now = vram ? NULL : ge_ram_span(at, 7u * step + 16u);
    for (int i = 0; i < TEXCACHE_LINES && !l; i++) {
        TexcacheLine *e = &s_texcache[i];
        if (e->used && e->at == at && e->step == step) l = e;
        else if (e->used < oldest->used) oldest = e;
    }
    if (l) {
        int old = l->old;
        for (uint32_t y = 0; now && !old && y < 8u; y++) old = memcmp(l->bytes + y * 16u, now + y * step, 16u) != 0;
        s_texcache_prim_held = 1;
        if (old) {
            if (vram) s_texcache_prim_vram = 1; else s_texcache_prim_ram = 1;
            s_texcache_prim_sure |= l->sure;
            texcache_name(vram);
        }
    } else {
        l = oldest;
        if (l->used) s_texcache_vram -= l->vram;
        l->at = at; l->step = step; l->vram = vram; l->old = 0; l->sure = 0;
        s_texcache_vram += vram;
        for (uint32_t y = 0; y < 8u; y++) {
            if (now) memcpy(l->bytes + y * 16u, now + y * step, 16u);
            else memset(l->bytes + y * 16u, 0, 16u);
        }
    }
    l->sure |= sure;
    l->used = ++s_texcache_clock;
}

/* The texel range [lo, hi] of one axis, of `size` texels: wrapped or clamped into it. */
static void texcache_axis(float lo, float hi, int size, int clamp, int *a, int *b) {
    const float top = (float)(size - 1);
    if (!clamp && (lo < 0.0f || hi > top)) { lo = 0.0f; hi = top; }
    *a = (int)(lo < 0.0f ? 0.0f : lo > top ? top : lo);
    *b = (int)(hi < 0.0f ? 0.0f : hi > top ? top : hi);
}

/* A primitive of `n` corners is about to be drawn: it reads its texture's lines, and then writes over lines in VRAM. */
static void texcache_draw(const Vtx *const *v, int n, int persp) {
    static const uint8_t bits_of[16] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8, 8, 8, 8, 8, 8 };
    float u0 = 0, u1 = 0, v0 = 0, v1 = 0, x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    for (int i = 0; i < n; i++) {
        const float rw = persp && v[i]->rw != 0.0f ? v[i]->rw : 1.0f, u = floorf(v[i]->u / rw), t = floorf(v[i]->v / rw);
        if (!i || u < u0) u0 = u;
        if (!i || u > u1) u1 = u;
        if (!i || t < v0) v0 = t;
        if (!i || t > v1) v1 = t;
        if (!i || v[i]->x < x0) x0 = v[i]->x;
        if (!i || v[i]->x > x1) x1 = v[i]->x;
        if (!i || v[i]->y < y0) y0 = v[i]->y;
        if (!i || v[i]->y > y1) y1 = v[i]->y;
    }
    int cx0, cy0, cx1, cy1;
    ge_time_scissor(&cx0, &cy0, &cx1, &cy1);
    if (!(x1 >= (float)cx0 && x0 <= (float)cx1 && y1 >= (float)cy0 && y0 <= (float)cy1)) return;   /* draws nothing */
    if (n == 3 && ge.cull_enable && !ge.clear &&
        (v[1]->x - v[0]->x) * (v[2]->y - v[0]->y) - (v[2]->x - v[0]->x) * (v[1]->y - v[0]->y) < 0.0f) return;
    if (ge.tex_enable && !ge.clear && ge.tex_w > 0 && ge.tex_h > 0) {
        const uint32_t fmt = ge.tex_fmt & 15u, bits = bits_of[fmt], dxt = fmt >= 8u;
        const uint32_t pitch = ge_tex_row_bytes(ge.tex_bufw ? ge.tex_bufw : (uint32_t)ge.tex_w, bits) * (dxt ? 4u : 1u);
        const uint32_t phys = SR_PHYS(ge.tex_addr), vram = phys >= 0x04000000u && phys < 0x04800000u;
        /* The far corner's texel is not read by a sprite or triangle that ends on it; linear filtering reads one more each way. */
        const float more = (ge.tex_filter & 0x101u) ? 1.0f : 0.0f;
        int ua, ub, va, vb;
        texcache_axis(u0 - more, (u1 > u0 ? u1 - 1.0f : u1) + more, ge.tex_w, (int)(ge.tex_wrap & 1u), &ua, &ub);
        texcache_axis(v0 - more, (v1 > v0 ? v1 - 1.0f : v1) + more, ge.tex_h, (int)(ge.tex_wrap >> 8 & 1u), &va, &vb);
        /* 16-byte columns and 8-row groups; a row of blocks for a compressed texture. */
        const uint32_t c0 = (dxt ? (uint32_t)ua / 4u * (bits * 2u) : (uint32_t)ua * bits / 8u) / 16u;
        const uint32_t c1 = (dxt ? (uint32_t)ub / 4u * (bits * 2u) : (uint32_t)ub * bits / 8u) / 16u;
        const uint32_t r0 = (uint32_t)va / (dxt ? 32u : 8u), r1 = (uint32_t)vb / (dxt ? 32u : 8u);
        if ((uint64_t)(c1 - c0 + 1u) * (r1 - r0 + 1u) > TEXCACHE_LINES) texcache_flush();   /* it drops itself */
        else
            for (uint32_t r = r0; r <= r1; r++)
                for (uint32_t c = c0; c <= c1; c++)
                    texcache_read(phys + r * pitch * 8u + c * (ge.tex_swizzle ? 128u : 16u), ge.tex_swizzle ? 16u : pitch, (int)vram, n == 2);
    }
    if (!s_texcache_vram) return;
    /* The pixels of its box, which lie in VRAM. */
    const int32_t px0 = x0 > (float)cx0 ? (int32_t)x0 : cx0, px1 = x1 < (float)cx1 ? (int32_t)ceilf(x1) - 1 : cx1;
    const int32_t py0 = y0 > (float)cy0 ? (int32_t)y0 : cy0, py1 = y1 < (float)cy1 ? (int32_t)ceilf(y1) - 1 : cy1;
    if (px1 >= px0 && py1 >= py0)
        texcache_written(SR_PHYS(ge_fb_addr()), (ge.fbw ? ge.fbw : 512u) * ((ge.fbfmt & 3u) == 3u ? 4u : 2u),
                         (ge.fbfmt & 3u) == 3u ? 4u : 2u, (uint32_t)px0, (uint32_t)py0, (uint32_t)px1 + 1u, (uint32_t)py1 + 1u);
}

static long long tri_corner16(float v, float rw) {
    if (s_raster_mutant == GE_RASTER_MUTANT_SNAP_HALF) return (long long)floorf(v * 16.0f + 0.5f);
    return (long long)ge_corner16(v, rw);
}

/* ARM11 can convert a 32-bit edge to float without a library call. */
static inline float edge_to_float(long long e) {
    const int32_t narrow = (int32_t)e;
    return narrow == e ? (float)narrow : (float)e;
}

/* One triangle into the current target, or, during a wing pass (s_wing), into that wing
 * canvas: a host-only draw, so it charges no GE time and leaves guest depth alone. */
static void raster_tri(const Vtx *A, const Vtx *B, const Vtx *C, int persp) {
    if (vtx_nonfinite(A, B, C)) return;
    const int wing = s_wing != NULL;
    if (s_ge_timing_model && !wing) ge_time_tri(A, B, C, persp);   /* before the GPU hook: both backends charge alike */
    if (__builtin_expect(s_texcache_on, 0) && !wing) texcache_draw((const Vtx *const[]){ A, B, C }, 3, persp);
    if (!wing && (ge.ztest_enable || (ge.clear && (ge.clear_mode & 0x400u))) &&
        !ge_zbuf_prepare_current()) return;
    /* GPU capture seam: a registered backend takes the triangle (and reproduces culling,
     * depth, shading, blending on the GPU); if it declines it has already flushed, so the
     * software path below stays correctly ordered against prior GPU work. */
    if (s_gpu && s_gpu->tri && !wing) {
        uint64_t profile_started = ge_cpu_profile_begin();
        int handled = s_gpu->tri(A, B, C, persp);
        ge_cpu_profile_end(GE_CPU_GPU_HOOK, profile_started);
        /* gpuprim, not the counters below: a taken primitive returns before them. */
        if (handled) { s_stat.gpuprim++; return; }
    }

    float area=(B->x-A->x)*(C->y-A->y)-(C->x-A->x)*(B->y-A->y);
    if (area == 0.0f) { if (persp) s_stat.deg3d++; return; }

    /* Back-face culling, PPSSPP model (BinManager::AddTriangle): the rasterizer only draws
     * triangles whose SUBMITTED order has positive cross product (CCW in y-down screen
     * space); the cull MODE is realised by the caller submitting the vertices in straight
     * or reversed order (and flipping that per strip-triangle parity) — see draw_prim.
     * Applies in BOTH transform and through mode (TransformUnit computes cullType before
     * the through check). */
    static int nocull = -1;
    if (nocull < 0) nocull = getenv("SR_NOCULL") ? 1 : 0;
    if (ge.cull_enable && !ge.clear && !nocull) {
        if (area < 0.0f) { s_stat.cull++; return; }
    }
    if (persp) s_stat.tri3d++; else s_stat.tri2d++;

    int minx=(int)floorf(fminf(A->x,fminf(B->x,C->x))), maxx=(int)ceilf(fmaxf(A->x,fmaxf(B->x,C->x)));
    int miny=(int)floorf(fminf(A->y,fminf(B->y,C->y))), maxy=(int)ceilf(fmaxf(A->y,fmaxf(B->y,C->y)));
    int cx1 = ge.scis_x1 > 0 ? ge.scis_x1 : 0,   cy1 = ge.scis_y1 > 0 ? ge.scis_y1 : 0;
    const int last_col = raster_columns() - 1;
    int cx2 = (int)ge.scis_x2 < last_col ? (int)ge.scis_x2 : last_col;
    int cy2 = ge.scis_y2 < 271 ? ge.scis_y2 : 271;
    if (wing) { cx1 = s_wing_x0; cx2 = s_wing_x1; }
    if (minx < cx1) minx = cx1;
    if (maxx > cx2) maxx = cx2;
    if (miny < cy1) miny = cy1;
    if (maxy > cy2) maxy = cy2;
    if (minx > maxx || miny > maxy) return;

    /* Coverage uses EXACT integer edge functions on coordinates snapped to the PSP's native
     * 28.4 subpixel grid, with a top-left fill rule. The previous float test (w<0 reject)
     * evaluated shared edges with different rounding in each neighbouring triangle, so dense
     * meshes both dropped pixels (cracks -> models dissolve into noise) and double-drew them
     * (blended seams). Integer edges give each edge pixel to exactly one triangle. */
    long long ax=tri_corner16(A->x,A->rw), ay=tri_corner16(A->y,A->rw);
    long long bx=tri_corner16(B->x,B->rw), by=tri_corner16(B->y,B->rw);
    long long cxx=tri_corner16(C->x,C->rw), cyy=tri_corner16(C->y,C->rw);
    long long area2 = (bx-ax)*(cyy-ay) - (cxx-ax)*(by-ay);
    if (area2 == 0) { if (persp) s_stat.deg3d++; return; }
    const Vtx *VA=A, *VB=B, *VC=C;
    if (area2 < 0) {  /* normalise winding so the interior is the positive side */
        const Vtx *t=VB; VB=VC; VC=t;
        long long tt; tt=bx; bx=cxx; cxx=tt; tt=by; by=cyy; cyy=tt;
        area2 = -area2;
    }

    float inv = 1.0f / (float)area2;

    int textured = ge.tex_enable && !ge.clear && ge.tex_addr;
    int gouraud  = ge.shade_gouraud;
    const int hl_varies = A->highlight != C->highlight || B->highlight != C->highlight;
    int use_z    = persp ? ge.ztest_enable : thru_ztest();
    int use_fog  = persp && ge.fog_enable && !ge.clear;
    s_in3d = persp;

    /* Attribute deltas relative to VC: attr = VCattr + w0*(VA-VC) + w1*(VB-VC). Attributes are
     * recomputed per covered pixel from the integer weights, so identical geometry always
     * produces identical z/uv (no incremental float drift between passes). */
#define AT_SETUP(n, f) float n##_ac=(VA->f)-(VC->f), n##_bc=(VB->f)-(VC->f)
#define AT_PIX(n, f)   float n=(VC->f)+w0f*n##_ac+w1f*n##_bc
    AT_SETUP(iu, u); AT_SETUP(iv, v); AT_SETUP(irw, rw); AT_SETUP(iz, z); AT_SETUP(ifog, fog);
    /* What u and v are divided by at each pixel: q/w of a projected coordinate, else 1/w. */
    const int proj = persp && VC->proj;
    const float div_c = proj ? VC->rq : VC->rw;
    const float div_ac = proj ? VA->rq - VC->rq : irw_ac, div_bc = proj ? VB->rq - VC->rq : irw_bc;
    /* Colours and measured texture coordinates step in whole numbers as a PSP's do (ge_shared.h, ge_plane). */
    const GeTriGrid grid = ge_tri_grid(ax, ay, bx, by, cxx, cyy, area2);
    GePlane colour[4] = { { 0, 0, 0 } };
    if (gouraud) {
        const int cr[3] = { VA->r, VB->r, VC->r }, cg[3] = { VA->g, VB->g, VC->g };
        const int cb[3] = { VA->b, VB->b, VC->b }, ca[3] = { VA->a, VB->a, VC->a };
        colour[0] = ge_plane(&grid, cr, 1);
        colour[1] = ge_plane(&grid, cg, 1);
        colour[2] = ge_plane(&grid, cb, 1);
        colour[3] = ge_plane(&grid, ca, 1);
    }
    const int uvq_on = textured && (persp || ge_picture_triangle(&ge, VA, VB, VC)) &&
                       ge_uvq_measured(VA, VB, VC, (float)ge.tex_w, (float)ge.tex_h);
    GeUvq uvq;
    if (uvq_on) uvq = ge_uvq(&grid, VA, VB, VC);

    /* Edge functions at pixel centres: e0 along VA->VB (weights VC), e1 along VB->VC
     * (weights VA), e2 along VC->VA (weights VB). Bias 0 keeps E==0 pixels only on
     * top (dy==0, dx>0) and left (dy<0) edges. */
    long long dx0=bx-ax,  dy0=by-ay;
    long long dx1=cxx-bx, dy1=cyy-by;
    long long dx2=ax-cxx, dy2=ay-cyy;
    float w0_dx = -(float)dy1 * 16.0f * inv, w1_dx = -(float)dy2 * 16.0f * inv;
    float w0_dy =  (float)dx1 * 16.0f * inv, w1_dy =  (float)dx2 * 16.0f * inv;
    long long bias0 = (dy0 < 0 || (dy0 == 0 && dx0 > 0)) ? 0 : -1;
    long long bias1 = (dy1 < 0 || (dy1 == 0 && dx1 > 0)) ? 0 : -1;
    long long bias2 = (dy2 < 0 || (dy2 == 0 && dx2 > 0)) ? 0 : -1;
    if (s_raster_mutant == GE_RASTER_MUTANT_FILL_BOTTOM_RIGHT) {
        bias0 = (dy0 > 0 || (dy0 == 0 && dx0 < 0)) ? 0 : -1;
        bias1 = (dy1 > 0 || (dy1 == 0 && dx1 < 0)) ? 0 : -1;
        bias2 = (dy2 > 0 || (dy2 == 0 && dx2 < 0)) ? 0 : -1;
    }
    /* raster_tri_lod_span: the level of detail of a triangle (#1373), measured on a PSP-3000
     * (PSP-GE-MIP-001: a-quad-w1to4, s-s1-w1to8 and the varying-w confirmation cells; the
     * largest of all four components, not u along x and v along y only: a-quad-v16-w1to8,
     * a-quad-v8-w1to8; two separate logarithms: a-quad-u48-w1to4). The GE
     * holds one value per span of 4 pixels of a row (x & ~3) and triangle, read at the span's
     * reference pixel: its second pixel, or its first covered pixel when that lies further
     * right. The automatic mode is log16(rho) - log16(q), two quantised logarithms like the
     * slope mode's, with rho the largest |screen gradient| of u * q and v * q (the planes the
     * triangle interpolates, in level-0 texels) and q the 1/w at the reference pixel; the
     * slope mode reads that q too. A per-fragment, perspective-correct footprint does not
     * match those two cells. A projected coordinate (GeVtx.proj) was not measured: the automatic
     * mode takes what its u and v are divided by, q/w, and the slope mode keeps 1/w. */
    /* Only automatic and slope modes read the span. Without mip levels, shade()
     * needs the footprint only to choose between different filters. */
    const int mip = textured && ge_tex_mip_active(&ge);
    const int auto_lod = mip && ge.tex_level_mode == 0u;
    const int use_span = auto_lod || (mip && ge.tex_level_mode == 2u);
    const int use_footprint = textured && !mip && (ge.tex_filter & 1u) != ((ge.tex_filter >> 8) & 1u);
    int lod_rho16 = 0;
    if (auto_lod)
        lod_rho16 = ge_lod_log16(ge_tri_lod_rho(w0_dx, w1_dx, w0_dy, w1_dy, iu_ac, iu_bc, iv_ac, iv_bc));
    long long px0 = (long long)minx*16 + 8, py0 = (long long)miny*16 + 8;
    long long e0r = dx0*(py0-ay)  - dy0*(px0-ax);
    long long e1r = dx1*(py0-by)  - dy1*(px0-bx);
    long long e2r = dx2*(py0-cyy) - dy2*(px0-cxx);

    uint8_t *dst = direct_rgba(minx, miny, maxx - minx + 1, maxy - miny + 1, use_z);
    draw_texture_begin((maxx - minx + 1) * (maxy - miny + 1), 0);
    for (int y=miny; y<=maxy; y++, e0r+=dx0*16, e1r+=dx1*16, e2r+=dx2*16) {
        long long e0=e0r, e1=e1r, e2=e2r;
        int span_x = -1, span_ref = 0;   /* raster_tri_lod_span, per row */
        for (int x=minx; x<=maxx; x++, e0-=dy0*16, e1-=dy1*16, e2-=dy2*16) {
            if ((e0+bias0) < 0 || (e1+bias1) < 0 || (e2+bias2) < 0) continue;
            if (use_span && (x & ~3) != span_x) {
                span_x = x & ~3;
                span_ref = x > span_x + 1 ? x : span_x + 1;
            }
            float w0f = edge_to_float(e1)*inv, w1f = edge_to_float(e2)*inv;
            AT_PIX(irw, rw); AT_PIX(iz, z); AT_PIX(ifog, fog);
            if (!zrange_ok(iz, persp)) { if (s_stat_on > 0) s_stat.zrange++; continue; }

            int r, g, b, a;
            if (gouraud) {
                r = ge_colour_at(&colour[0], x * 16ll + 8, y * 16ll + 8);
                g = ge_colour_at(&colour[1], x * 16ll + 8, y * 16ll + 8);
                b = ge_colour_at(&colour[2], x * 16ll + 8, y * 16ll + 8);
                a = ge_colour_at(&colour[3], x * 16ll + 8, y * 16ll + 8);
            }
            else         { r=C->r; g=C->g; b=C->b; a=C->a; }
            if (ge.clear) {
                who_init();
                if (x == s_who_x && y == s_who_y && s_pixwho_n < 400) {
                    s_pixwho_n++;
                    fprintf(stderr, "PIXWHO f=%" PRIu32 " CLEARTRI mode=0x%03" PRIx32 " z=%.0f persp=%d rgba=(%d,%d,%d,%d)\n",
                            s_ge_frame, ge.clear_mode, iz, persp, r, g, b, a);
                }
                clear_px(x, y, iz, r, g, b, a);
                continue;
            }

            float u = 0, fv = 0;
            float rho2 = 0.0f, lod_q = irw;
            int auto16 = 0;
            if (textured) {
                const float idiv = div_c + w0f * div_ac + w1f * div_bc;
                /* A pixel behind the projection takes one texel, below. That is asked of the pixel: the
                 * reference pixel can lie outside a thin triangle, and behind, for a pixel in front. */
                const int behind = proj && !(idiv > 0.0f);
                if (use_span) {
                    long long d = (long long)(span_ref - x);
                    float rw0 = edge_to_float(e1 - dy1 * 16 * d) * inv;
                    float rw1 = edge_to_float(e2 - dy2 * 16 * d) * inv;
                    lod_q = VC->rw + rw0 * irw_ac + rw1 * irw_bc;
                    if (auto_lod) {
                        const float lod_div = proj ? div_c + rw0 * div_ac + rw1 * div_bc : lod_q;
                        auto16 = behind ? ge_lod_log16(0.0f) : lod_rho16 - ge_lod_log16(lod_div);
                    }
                }
                AT_PIX(iu, u); AT_PIX(iv, v);
                float inv_rw = 1.0f;
                if (behind) {
                    ge_tex_divide(1, idiv, ge.tex_w, ge.tex_h, &u, &fv);
                } else if (persp) {
                    if (idiv != 0.0f) inv_rw = 1.0f / idiv;
                    u = iu * inv_rw; fv = iv * inv_rw;
                } else { u = iu; fv = iv; }
                if (use_footprint && !behind) {
                    float iu_dx = w0_dx * iu_ac + w1_dx * iu_bc;
                    float iv_dx = w0_dx * iv_ac + w1_dx * iv_bc;
                    float iu_dy = w0_dy * iu_ac + w1_dy * iu_bc;
                    float iv_dy = w0_dy * iv_ac + w1_dy * iv_bc;
                    if (persp) {
                        float irw_dx = w0_dx * div_ac + w1_dx * div_bc;
                        float irw_dy = w0_dy * div_ac + w1_dy * div_bc;
                        iu_dx = (iu_dx - u * irw_dx) * inv_rw;
                        iv_dx = (iv_dx - fv * irw_dx) * inv_rw;
                        iu_dy = (iu_dy - u * irw_dy) * inv_rw;
                        iv_dy = (iv_dy - fv * irw_dy) * inv_rw;
                    }
                    rho2 = tex_footprint_rho2(iu_dx, iv_dx, iu_dy, iv_dy);
                }
                /* Cut towards zero before the sampler rounds down (case 289, ge_shared.h GePlane). */
                if (uvq_on) ge_uvq_at(&uvq, x * 16ll + 8, y * 16ll + 8, &u, &fv);
                else if (!proj) {
                    u = truncf(u * 16.0f) * (1.0f / 16.0f);
                    fv = truncf(fv * 16.0f) * (1.0f / 16.0f);
                }
            }
            uint32_t hl = C->highlight;
            if (gouraud && hl_varies) {
                hl = 0u;
                for (int sh = 0; sh < 24; sh += 8) {
                    const float ha = (float)((VA->highlight >> sh) & 0xFFu), hb = (float)((VB->highlight >> sh) & 0xFFu);
                    const float hc = (float)((VC->highlight >> sh) & 0xFFu);
                    hl |= (uint32_t)clamp8((int)(hc + w0f*(ha - hc) + w1f*(hb - hc))) << sh;
                }
            }
            int fog = use_fog ? (int)(clampf01(ifog) * 256.0f) : 256;

            int sr,sg,sb,sa;
            if (!shade(u,fv,rho2,auto16,lod_q,fog,r,g,b,a,hl,&sr,&sg,&sb,&sa)) continue;

            /* SR_PIXWHO=x,y: log every triangle that writes the chosen pixel — identifies
             * which draw owns a misrendered region without guessing from geometry. */
            {
                who_init();
                if (x == s_who_x && y == s_who_y && s_pixwho_n < 400) {
                    s_pixwho_n++;
                    /* 99999: a word past the buffer's last row, which s_zbuf does not hold. */
                    uint32_t zidx = (uint32_t)(y * (int)zbuf_stride() + x);
                    const int zcached = zidx < s_zbuf_guest_rows * zbuf_stride();
                    unsigned curz = zcached ? s_zbuf[zidx] : 99999u;
                    /* zpass: the verdict the depth test will actually give this pixel. */
                    int zpass = 1;
                    if (use_z && zcached) {
                        uint16_t zv = clamp_z(iz);
                        switch (ge.ztest & 7) {
                            case 0: zpass = 0; break;
                            case 2: zpass = (zv == curz); break;
                            case 3: zpass = (zv != curz); break;
                            case 4: zpass = (zv <  curz); break;
                            case 5: zpass = (zv <= curz); break;
                            case 6: zpass = (zv >  curz); break;
                            case 7: zpass = (zv >= curz); break;
                            default: zpass = 1;
                        }
                    }
                    fprintf(stderr, "PIXWHO f=%" PRIu32 " d=%" PRIu32 " persp=%d clear=%d vtype=0x%06" PRIx32 " tex=%d/0x%08" PRIx32 " vcol=(%d,%d,%d,%d) uv=(%.2f,%.2f) rgba=(%d,%d,%d,%d) fog=%d z=%.0f zt=%d/%d zcur=%u zpass=%d zw=%d zr=[%" PRIu32 ",%" PRIu32 "] blend=%d/%06" PRIx32 " world_t=(%.4g,%.4g,%.4g) tri=A(%.1f,%.1f,%.0f)B(%.1f,%.1f,%.0f)C(%.1f,%.1f,%.0f)\n",
                            s_ge_frame, s_rt_draw, persp, ge.clear, ge.vtype, ge.tex_enable, ge.tex_addr,
                            r, g, b, a, u, fv,
                            sr, sg, sb, sa, fog, iz,
                            use_z ? (int)(ge.ztest & 7) : -1, ge.ztest_enable, curz, zpass,
                            !ge.zwrite_disable, ge.minz, ge.maxz,
                            ge.blend_enable, ge.blend_mode,
                            ge.world[9], ge.world[10], ge.world[11],
                            A->x, A->y, A->z, B->x, B->y, B->z, C->x, C->y, C->z);
                }
            }
            if (dst) direct_pixel(dst + 4u * ((y - miny) * (ge.fbw ? ge.fbw : 512u) + x - minx), sr,sg,sb,sa);
            else put_px_rgba_tested(x,y,clamp_z(iz),use_z,sr,sg,sb,sa);
        }
    }
    s_draw_tex.bytes = NULL;
#undef AT_SETUP
#undef AT_PIX
}

static void wide_fresh(void);
static void wide_tri(const Vtx *A, const Vtx *B, const Vtx *C, int persp);

/* Motion tap: the primitive a PRIM published for a raster call ends when raster_tri returns,
 * on every path through it (a backend that took it, the software rasterizer, a drop), and
 * before any wing copy, which is not the target's draw. */
static void raster_tri_and_wings(const Vtx *A, const Vtx *B, const Vtx *C, int persp) {
    if (__builtin_expect(s_wide_d != 0, 0)) {
        wide_fresh();
        s_wide_run.count = 0;
        raster_tri(A, B, C, persp);
        if (s_motion_tap) s_motion_tap->rastered(s_motion_tap->user, A, B, C);
        wide_tri(A, B, C, persp);
        return;
    }
    raster_tri(A, B, C, persp);
    if (s_motion_tap) s_motion_tap->rastered(s_motion_tap->user, A, B, C);
}

/* Antialiased lines (ANTIALIASENABLE, 0x25), measured on a PSP-3000 with system software 6.61
 * (PSP-GE-AALINE-001, #3325, issuecomment-7266785572). With the bit on, outside clear mode:
 *   - a line lights the same pixels as with it off;
 *   - a pixel's primary alpha is 128 - 256 * |d|, to within 1, where d is the minor-axis
 *     distance in pixels from the pixel's centre to the line (positive below or right of it).
 *     It replaces the vertex alpha outright, before the texture function, so REPLACE RGB keeps
 *     it, MODULATE multiplies it by the texel's alpha and REPLACE RGBA overwrites it;
 *   - the vertex texture coordinates are ignored: the texel point is the pixel's integer drawing
 *     coordinate, moved one pixel across the line on the minor axis (+1 when the centre lies
 *     above or left of the line, -1 when below, right of or on it), scaled by size / 512 on each
 *     axis, in through and transform mode alike;
 *   - the texture's own filter samples that point (nearest: one texel; bilinear: a texel
 *     boundary on a 512-texel axis, so the two texels either side).
 * d and its sign come from the vertices on the GE's 1/16-pixel grid in integer arithmetic
 * (ge_line_aa_dist), so a centre exactly on the line is exactly on it: in float32 some centres of a
 * long exact diagonal land a hair to either side and would move their texel the wrong way.
 * The rounding of the alpha's last unit, other slopes, lengths, texture sizes and wrap modes than
 * those drawn, clear mode, flat shading and mip levels are not measured; which pixels a segment
 * draws, and that a strip draws each segment on its own, are (ge_line_span, #3340). Rounding to the nearest unit is this file's
 * choice within the measured +-1, and so are leaving clear mode unantialiased (a clear-mode line writes
 * its vertices' alpha, #3249) and replacing the
 * alpha flat shading picks. So is how a line's vertices reach the 1/16 grid: every vertex, through
 * or transform mode, is rounded to the nearest 1/16 (ge_line_aa_grid). Every published vertex lies on
 * the grid, so the measurement cannot tell that rule from another, and it differs from the
 * corners of triangles and sprites, which are rounded down (ge_corner16, ge_shared.h). An immediate-mode line (VAP, ge_imm_draw) takes
 * antialiasing from 0x25 like any other: VAP's own antialias flag is not applied, and how the PSP
 * combines the two is not measured.
 *
 * SR_GE_AA_LINE_MUTANT (ge-aa-line-mutants in mk/selftests.mk) breaks the rule one way per value,
 * each of which ge-cpu-profile-validate-selftest's antialiased-line cases must catch; 0, the
 * default, is the real code. 3, 4, 6, 7, 8 and 11 sit in ge_line_aa_texel and 14 in ge_line_before_end
 * (ge_shared.h, where the Vulkan backend takes the rule too), 15 in draw_line_vtx. */
#ifndef SR_GE_AA_LINE_MUTANT
#define SR_GE_AA_LINE_MUTANT 0
#endif

static int line_aa_on(void) {
#if SR_GE_AA_LINE_MUTANT == 1
    return 0;                                   /* the enable ignored */
#else
    return ge.line_aa && !ge.clear;
#endif
}

/* Line rasterizer (DDA), used for prim types 1/2 in both modes. */
/* Motion tap: every point and line raster call is reported on entry, so what the tap cannot
 * place is seen whichever path drew it (a PRIM, a patch, immediate mode). */
static void draw_line_vtx(const Vtx *A, const Vtx *B, int persp) {
    if (s_wide_d) s_wide_run.count = 0;
    if (s_motion_tap) s_motion_tap->line_point(s_motion_tap->user, 2);
    if (vtx_nonfinite(A, B, NULL)) return;
    if (s_ge_timing_model) ge_time_line(A, B);
    if (s_gpu && s_gpu->line) {
        uint64_t profile_started = ge_cpu_profile_begin();
        int handled = s_gpu->line(A, B, persp);
        ge_cpu_profile_end(GE_CPU_GPU_HOOK, profile_started);
        /* gpuprim, not the counters below: a taken primitive returns before them. */
        if (handled) { s_stat.gpuprim++; return; }
    }
    if (ge.clear && (ge.clear_mode & 0x400) && !ge_zbuf_prepare_current()) return;
    float dx=B->x-A->x, dy=B->y-A->y;
    float len=fmaxf(fabsf(dx),fabsf(dy));
    int textured = ge.tex_enable && !ge.clear && ge.tex_addr;
    int use_z    = persp ? ge.ztest_enable : thru_ztest();
    int use_fog  = persp && ge.fog_enable && !ge.clear;
    const int aa = line_aa_on();
    s_in3d = persp;
    /* The pixels the PSP draws (ge_line_span, ge_shared.h): one per major-axis pixel the segment
     * crosses, each the pixel whose diamond it leaves before its end, so the first and the last
     * can be left out and a segment that leaves no diamond draws nothing (#3340). The minor
     * coordinate is the line's value at the centre of each major-axis pixel, truncated (ge_line_row). */
    const int xmajor = ge_line_xmajor(A->x, A->y, B->x, B->y);
    float a_major = xmajor ? A->x : A->y, d_major = xmajor ? dx : dy;
    float a_minor = xmajor ? A->y : A->x;
    const int dir = d_major < 0.0f ? -1 : 1;
#if SR_GE_AA_LINE_MUTANT == 15
    int p0 = (int)floorf(a_major), steps = (int)len;   /* (int)len pixels from the first vertex's */
    if (steps < 1) steps = 1;
#else
    int p0, steps;
    ge_line_span(A->x, A->y, B->x, B->y, xmajor, &p0, &steps);
#endif
    /* Only the pixels pixel_in_bounds can accept: a long line is never cut short (#5674). */
    {
        const int far = xmajor ? raster_columns() - 1 : 271;
        const int s1 = xmajor ? ge.scis_x1 : ge.scis_y1, s2 = xmajor ? ge.scis_x2 : ge.scis_y2;
        ge_line_clip_span(dir, s1 > 0 ? s1 : 0, s2 < far ? s2 : far, &p0, &steps);
    }
    /* The antialiased line on the 1/16 grid (ge_line_aa_dist). */
    const long long g_amaj = ge_line_aa_grid(a_major), g_amin = ge_line_aa_grid(a_minor);
    const long long g_dmaj = ge_line_aa_grid(xmajor ? B->x : B->y) - g_amaj;
    const long long g_dmin = ge_line_aa_grid(xmajor ? B->y : B->x) - g_amin;
    for (int i=0; i<steps; i++) {
        int p = p0 + i * dir;
        float t = d_major != 0.0f ? ((float)p + 0.5f - a_major) / d_major : 0.0f;
#if SR_GE_AA_LINE_MUTANT == 10
        const float minor_at = a_minor + (xmajor ? dy : dx) * t;
#endif
        const int q = ge_line_row(A->x, A->y, B->x, B->y, xmajor, p);
        t = clampf01(t);
        int x = xmajor ? p : q, y = xmajor ? q : p;
        float u=0, fv=0;
        float rho2 = 0.0f, lq = 1.0f;
        /* An antialiased line's coverage alpha and texel point (ge_line_aa_texel): the distance of
         * the pixel's centre from the line along the minor axis, positive below or right of it. */
#if SR_GE_AA_LINE_MUTANT == 10
        const float aa_dist = (float)q + 0.5f - minor_at;                 /* float32, not the grid */
        (void)g_amaj; (void)g_amin; (void)g_dmaj; (void)g_dmin; (void)ge_line_aa_dist;
#elif SR_GE_AA_LINE_MUTANT == 12
        const float aa_dist = (float)dir * ge_line_aa_dist(g_amaj, g_amin, g_dmaj, g_dmin, p, q);   /* side flipped in reverse */
#else
        const float aa_dist = aa ? ge_line_aa_dist(g_amaj, g_amin, g_dmaj, g_dmin, p, q) : 0.0f;
#endif
        if (aa && textured) {
            ge_line_aa_texel(x, y, xmajor, aa_dist, ge.tex_w, ge.tex_h, &u, &fv);
        } else if (textured) {
            float du_dt = B->u - A->u;
            float dv_dt = B->v - A->v;
            u  = A->u + du_dt*t;
            fv = A->v + dv_dt*t;
            if (persp) {
                lq = A->rw + (B->rw - A->rw)*t;
                const float da = A->proj ? A->rq : A->rw, db = A->proj ? B->rq : B->rw;
                const float d = da + (db - da)*t;
                ge_tex_divide(A->proj, d, ge.tex_w, ge.tex_h, &u, &fv);
                if (A->proj && !(d > 0.0f)) {
                    du_dt = dv_dt = 0.0f;
                } else if (d != 0.0f) {
                    du_dt = (du_dt - u * (db - da)) / d;
                    dv_dt = (dv_dt - fv * (db - da)) / d;
                }
            }
            float inv_len = 1.0f / (len > 0.0f ? len : 1.0f);
            rho2 = tex_footprint_rho2(du_dt * inv_len, dv_dt * inv_len, 0.0f, 0.0f);
        }
        const long long along = dir * (p * 16ll + 8 - g_amaj);
        int r = ge_line_colour(A->r, B->r, along, llabs(g_dmaj)), g = ge_line_colour(A->g, B->g, along, llabs(g_dmaj));
        int b = ge_line_colour(A->b, B->b, along, llabs(g_dmaj)), a = ge_line_colour(A->a, B->a, along, llabs(g_dmaj));
#if SR_GE_AA_LINE_MUTANT == 13
        if (aa) a = ge_line_aa_alpha(aa_dist);         /* before flat shading picks the alpha */
#endif
        if (!ge.shade_gouraud) { r=B->r; g=B->g; b=B->b; a=B->a; }
        const uint32_t hl = ge.shade_gouraud ? ge_highlight_lerp(A->highlight, B->highlight, t) : B->highlight;
#if SR_GE_AA_LINE_MUTANT == 2
        if (aa) (void)ge_line_aa_alpha(aa_dist);       /* the vertex alpha kept */
#elif SR_GE_AA_LINE_MUTANT != 9 && SR_GE_AA_LINE_MUTANT != 13
        if (aa) a = ge_line_aa_alpha(aa_dist);
#endif
        float lz = A->z+(B->z-A->z)*t;
        if (!zrange_ok(lz, persp)) { if (s_stat_on > 0) s_stat.zrange++; continue; }
        if (ge.clear) {
            clear_px(x, y, lz, r, g, b, a);
            continue;
        }
        int fog = use_fog ? (int)(clampf01(A->fog+(B->fog-A->fog)*t)*256.0f) : 256;
        int sr,sg,sb,sa;
#if SR_GE_AA_LINE_MUTANT == 5
        const uint32_t filter_kept = ge.tex_filter;
        if (aa) ge.tex_filter |= 0x101u;            /* bilinear forced */
        const int shaded = shade(u,fv,rho2,ge_lod_log16(sqrtf(rho2)),lq,fog,r,g,b,a,hl,&sr,&sg,&sb,&sa);
        ge.tex_filter = filter_kept;
        if (!shaded) continue;
#else
        if (!shade(u,fv,rho2,ge_lod_log16(sqrtf(rho2)),lq,fog,r,g,b,a,hl,&sr,&sg,&sb,&sa)) continue;
#endif
#if SR_GE_AA_LINE_MUTANT == 9
        if (aa) sa = ge_line_aa_alpha(aa_dist);        /* coverage after the texture function */
#endif
        put_px_rgba_tested(x,y,clamp_z(lz),use_z,sr,sg,sb,sa);
    }
}

static void draw_point_vtx(const Vtx *A, int persp) {
    if (s_wide_d) s_wide_run.count = 0;
    if (s_motion_tap) s_motion_tap->line_point(s_motion_tap->user, 1);
    if (vtx_nonfinite(A, NULL, NULL)) return;
    if (s_ge_timing_model) ge_time_point(A);
    if (s_gpu && s_gpu->point) {
        uint64_t profile_started = ge_cpu_profile_begin();
        int handled = s_gpu->point(A, persp);
        ge_cpu_profile_end(GE_CPU_GPU_HOOK, profile_started);
        /* gpuprim, not the counters below: a taken primitive returns before them. */
        if (handled) { s_stat.gpuprim++; return; }
    }
    if (!zrange_ok(A->z, persp)) { if (s_stat_on > 0) s_stat.zrange++; return; }
    if (ge.clear) {
        if ((ge.clear_mode & 0x400) && !ge_zbuf_prepare_current()) return;
        clear_px((int)A->x, (int)A->y, A->z, A->r, A->g, A->b, A->a);
        return;
    }
    int textured = ge.tex_enable && ge.tex_addr;
    float u=0, fv=0;
    if (textured) {
        u=A->u; fv=A->v;
        if (persp) ge_tex_divide(A->proj, A->proj ? A->rq : A->rw, ge.tex_w, ge.tex_h, &u, &fv);
    }
    int fog = (persp && ge.fog_enable) ? (int)(clampf01(A->fog)*256.0f) : 256;
    s_in3d = persp;
    int sr,sg,sb,sa;
    if (!shade(u,fv,0.0f,ge_lod_log16(0.0f),persp ? A->rw : 1.0f,fog,A->r,A->g,A->b,A->a,A->highlight,&sr,&sg,&sb,&sa)) return;
    int use_z = persp ? ge.ztest_enable : thru_ztest();
    put_px_rgba_tested((int)A->x,(int)A->y,clamp_z(A->z),use_z,sr,sg,sb,sa);
}

/* ---- 3D T&L pipeline ---- */

/* Multiply 4×3 column-major matrix by vec3. Returns vec3. (World/View transforms) */
static inline __attribute__((always_inline))
void mat43_mul(const float *m, float ix, float iy, float iz, float *ox, float *oy, float *oz) {
    *ox = m[0]*ix + m[3]*iy + m[6]*iz + m[9];
    *oy = m[1]*ix + m[4]*iy + m[7]*iz + m[10];
    *oz = m[2]*ix + m[5]*iy + m[8]*iz + m[11];
}

/* Rotate a vec3 by the upper 3×3 of a 4×3 matrix (no translation; for normals). */
static void mat33_mul(const float *m, float ix, float iy, float iz, float *ox, float *oy, float *oz) {
    *ox = m[0]*ix + m[3]*iy + m[6]*iz;
    *oy = m[1]*ix + m[4]*iy + m[7]*iz;
    *oz = m[2]*ix + m[5]*iy + m[8]*iz;
}

/* pspautotests gpu/depth/precision: the projection adds z times a coefficient
 * to a constant w. Align before adding, as for viewport depth. A small negative
 * product can disappear too. Rows with x or y terms are unmeasured. */
static int translated_w(const float *m) {
    return !g_ge_whole_depth && m[15] != 0 && m[11] != 0 && m[3] == 0 && m[7] == 0;
}

/* Multiply 4×4 column-major matrix by vec3, returning vec4 (clip space). (Proj transform) */
static inline __attribute__((always_inline))
void mat44_mul(const float *m, float ix, float iy, float iz, float *ox, float *oy, float *oz, float *ow) {
    *ox = m[0]*ix + m[4]*iy + m[8]*iz  + m[12];
    *oy = m[1]*ix + m[5]*iy + m[9]*iz  + m[13];
    *oz = m[2]*ix + m[6]*iy + m[10]*iz + m[14];
    *ow = translated_w(m) ? ge_f24_add(m[11]*iz, m[15]) : m[3]*ix + m[7]*iy + m[11]*iz + m[15];
}

static float c8f(uint32_t col, int chan) { return (float)((col >> (chan*8)) & 0xFF) * (1.0f/255.0f); }

/* The power of the specular and powered-diffuse terms, written once in the subset of C and GLSL
 * the two share, so the CPU T&L here and the GPU T&L (shaders/psp_tnl.vert) compute the same bits
 * (#318). These helpers give C the names the shared text uses.
 *
 * MEASURED: pspautotests gpu/lighting/specular (a PSP recording; its source states the formula).
 * Our own PSP-GE-LIGHT-001 fits it to about two units of 255 (docs/HARDWARE_ORACLE.md). */
#define GE_POW_FN static inline
static inline int floatBitsToInt(float f) { int32_t i; memcpy(&i, &f, 4); return i; }
static inline float intBitsToFloat(int i) { float f; int32_t v = i; memcpy(&f, &v, 4); return f; }
static inline float ge_f(int i) { return (float)i; }
static inline int ge_i(float f) { return (int)f; }
/* ---- BEGIN ge_light_pow (shared text: identical in src/rt/ge.c and shaders/psp_tnl.vert) ---- */
/* x^e as the GE's lighting computes it: exp2(e * log2(x)), with log2 and exp2 each a straight
 * line between powers of two, which is what a float's own bits hold: its exponent and mantissa
 * read as one integer are log2(x) in steps of 2^-23. The result is held at 1. x at or below 0
 * counts as 0, whose bits stand for 2^-127, so an exponent of 0 gives 1 there too. `e` is finite
 * (ge.c light_exponent). One integer to float conversion and one product, both correctly
 * rounded in C and in Vulkan, and no float sum, so the two copies give the same bits. */
GE_POW_FN float ge_light_pow(float x, float e) {
    int l = (x > 0.0f ? floatBitsToInt(x) : 0) - 0x3F800000;
    float p = ge_f(l) * e;
    if (p >= 0.0f) return 1.0f;
    if (p <= -1065353216.0f) return 0.0f;   /* -0x3F800000: at or below 2^-127 */
    return intBitsToFloat(0x3F800000 + ge_i(p));
}
/* ---- END ge_light_pow ---- */
#undef GE_POW_FN

float ge_light_pow_for_test(float x, float e) { return ge_light_pow(x, e); }

/* A lighting exponent register as the GE uses it: the top 4 bits of the mantissa, so 5.1 acts as
 * 5 and 0.3 as 0.296875. The cut is stated by the source of the recording pspautotests
 * gpu/lighting/specular for the material's exponent; it is not MEASURED, because the recorded
 * values fit a cut and an uncut exponent alike. For a spot light's it is assumed. A register
 * holding an infinity or a NaN acts as a very large number of its sign (MEASURED for a spot
 * light's, gpu/commands/light). */
static float light_exponent(float e) {
    int bits = floatBitsToInt(e) & ~0x7FFFF;
    if ((bits & 0x7F800000) == 0x7F800000) return bits < 0 ? -0x1p64f : 0x1p64f;
    return intBitsToFloat(bits);
}

/* Lighting inputs that only depend on GE registers: the material and scene colours as
 * floats, each light's colours, and a directional light's normalized direction. They are
 * the expressions light_vertex would otherwise evaluate for every vertex, computed once after
 * the GE state last changed (every list command bumps s_ge_state_serial), so every value
 * is bit-identical to the per-vertex evaluation. */
typedef struct {
    int on, comp, type;
    float lx, ly, lz;            /* direction (normalized) for directional lights, else position */
    float acol[3], dcol[3], scol[3];
    int spot;                    /* a spot light: the three values below apply */
    float dir[3], spot_exp, spot_cut;   /* normalized direction, light_exponent, cutoff cosine */
} LightConst;
typedef struct {
    uint32_t serial;
    int valid;
    float mat_amb[3], mat_dif[3], mat_spe[3], emissive[3], amb[3];
    uint32_t mat_update;         /* material_update_bits */
    float eye[3];                /* towards the camera: the view matrix's third column */
    float spec_exp;              /* light_exponent of the material's */
    int separate;                /* separate_highlight */
    LightConst light[4];
} LightConsts;
static LightConsts s_light_consts;

/* A spot light's direction and cutoff registers as the GE uses them: one that holds an infinity or
 * a NaN acts as a very large number of its sign (MEASURED, gpu/commands/light "Spot NAN",
 * "Spot 1.0 cutoff=NAN" and their neighbours). `big` stands for it. */
static float light_finite(float v, float big) {
    if (isfinite(v)) return v;
    return signbit(v) ? -big : big;
}

/* LIGHTMODE 1 adds the highlight to the texture function's result instead of to the vertex colour.
 * Without a texture both modes give the same colour (MEASURED on a PSP-3000, #5671), so only a
 * textured draw carries the highlight apart. */
static int separate_highlight(void) {
    return ge.light_mode && ge.tex_enable && !ge.clear;
}

/* The MATERIALUPDATE bits the current draw uses: they take a material colour from the vertex, so
 * they do nothing for a vertex type without a colour (PSP-3000, #5669). */
static uint32_t material_update_bits(void) {
    return (ge.vtype & (7u << 2)) ? ge.mat_update : 0u;   /* vertex type bits 2-4: the colour format */
}

static const LightConsts *light_consts(void) {
    LightConsts *lc = &s_light_consts;
    if (lc->valid && lc->serial == s_ge_state_serial) return lc;
    for (int ch = 0; ch < 3; ch++) {
        lc->mat_amb[ch] = c8f(ge.material, ch);
        lc->mat_dif[ch] = c8f(ge.mat_diffuse, ch);
        lc->mat_spe[ch] = c8f(ge.mat_specular, ch);
        lc->emissive[ch] = c8f(ge.mat_emissive, ch);
        lc->amb[ch] = c8f(ge.amb_color, ch);
    }
    lc->mat_update = material_update_bits();
    for (int k = 0; k < 3; k++) lc->eye[k] = ge.view[3 * k + 2];
    lc->spec_exp = light_exponent(ge.spec_coef);
    lc->separate = separate_highlight();
    /* Only the optional T&L upload needs the registers of disabled lights. */
    const int upload = s_gpu && s_gpu->tnl_prim && ge_tnl_enabled();
    for (int i = 0; i < 4; i++) {
        LightConst *l = &lc->light[i];
        l->on = ge.light_on[i] != 0;
        if (!l->on && !upload) continue;
        l->comp = (int)(ge.light_type[i] & 3);
        l->type = (int)((ge.light_type[i] >> 8) & 3);
        float lx = ge.light_pos[i][0], ly = ge.light_pos[i][1], lz = ge.light_pos[i][2];
        if (l->type == 0) {   /* directional: position register holds the direction */
            float d = sqrtf(lx*lx + ly*ly + lz*lz);
            if (d > 0.0f) { lx/=d; ly/=d; lz/=d; }
        }
        l->lx = lx; l->ly = ly; l->lz = lz;
        for (int ch = 0; ch < 3; ch++) {
            l->acol[ch] = c8f(ge.light_acol[i], ch);
            l->dcol[ch] = c8f(ge.light_dcol[i], ch);
            l->scol[ch] = c8f(ge.light_scol[i], ch);
        }
        l->spot = l->type == 2;
        if (!l->spot && !upload) continue;
        float dd = 0.0f;
        for (int k = 0; k < 3; k++) {
            l->dir[k] = light_finite(ge.light_dir[i][k], 1e18f);
            dd += l->dir[k]*l->dir[k];
        }
        dd = sqrtf(dd);
        for (int k = 0; k < 3; k++) if (dd > 0.0f) l->dir[k] /= dd;
        l->spot_exp = light_exponent(ge.light_spot_exp[i]);
        /* Compared with a cosine, so everything past 2 acts alike. */
        const float cut = light_finite(ge.light_spot_cut[i], 2.0f);
        l->spot_cut = cut < -2.0f ? -2.0f : cut > 2.0f ? 2.0f : cut;
    }
    lc->serial = s_ge_state_serial;
    lc->valid = 1;
    return lc;
}

/* Whether light l's specular term adds exactly +0 to every channel. light_vertex adds
 * att*scol*ms*s per channel, where att and the power s are in [0, 1] and the light's specular colour
 * scol and the material's specular colour ms are in [0, 1]: when scol or ms is zero in each channel,
 * the product before s is +0, so the sum is +0, also when the compiler fuses the add into a
 * multiply-add. Real titles light with a black material specular often (Hot Shots Tennis's
 * court: every lit vertex has two specular lights, #1296), and each such light skips a half vector
 * and a power per vertex.
 *
 * SR_GE_SPECULAR_SKIP_MUTANT (ge-specular-skip-mutants only; never in a product build)
 * breaks the skip: 2, 4 and 5 leave the green, blue or red channel untested, 3 tests the
 * specular colour register where MATERIALUPDATE takes the vertex colour, and 6 never skips (the
 * output stays right; only g_ge_specular_skips shows the work). */
#ifndef SR_GE_SPECULAR_SKIP_MUTANT
#define SR_GE_SPECULAR_SKIP_MUTANT 0
#endif
unsigned long g_ge_specular_skips;
static int light_specular_black(const LightConst *l, float msr, float msg, float msb) {
#if SR_GE_SPECULAR_SKIP_MUTANT == 2
    (void)msg;
    return (l->scol[0] == 0.0f || msr == 0.0f) && (l->scol[2] == 0.0f || msb == 0.0f);
#elif SR_GE_SPECULAR_SKIP_MUTANT == 4
    (void)msb;
    return (l->scol[0] == 0.0f || msr == 0.0f) && (l->scol[1] == 0.0f || msg == 0.0f);
#elif SR_GE_SPECULAR_SKIP_MUTANT == 5
    (void)msr;
    return (l->scol[1] == 0.0f || msg == 0.0f) && (l->scol[2] == 0.0f || msb == 0.0f);
#elif SR_GE_SPECULAR_SKIP_MUTANT == 6
    (void)l; (void)msr; (void)msg; (void)msb;
    return 0;
#elif SR_GE_SPECULAR_SKIP_MUTANT == 3
    (void)msr; (void)msg; (void)msb;
    const LightConsts *lc = light_consts();
    return (l->scol[0] == 0.0f || lc->mat_spe[0] == 0.0f) &&
           (l->scol[1] == 0.0f || lc->mat_spe[1] == 0.0f) &&
           (l->scol[2] == 0.0f || lc->mat_spe[2] == 0.0f);
#else
    return (l->scol[0] == 0.0f || msr == 0.0f) &&
           (l->scol[1] == 0.0f || msg == 0.0f) &&
           (l->scol[2] == 0.0f || msb == 0.0f);
#endif
}

/* Per-vertex lighting in world space: emissive + scene ambient, plus per-light
 * ambient/diffuse/specular for up to 4 directional, point and spot lights.
 * Material colours come from the registers or the vertex colour per MATERIALUPDATE bits. */
/* *highlight is the specular sum as 0x00BBGGRR where it is kept apart (separate_highlight), else 0. */
/* Returns 0 when a lit channel is not finite. A NaN or infinite channel makes the
 * (int) conversion below host UB and the written pixel meaningless, so the caller fails the
 * primitive closed instead (CVtx::nf). Only a finite result is a defined pixel. */
static int light_vertex(float wx, float wy, float wz, float nx, float ny, float nz,
                        int vr, int vg, int vb, int va, int *lr, int *lg, int *lb, int *la,
                        uint32_t *highlight) {
    const LightConsts *lc = light_consts();
    float vrf = vr*(1.0f/255.0f), vgf = vg*(1.0f/255.0f), vbf = vb*(1.0f/255.0f);
    /* Lit alpha = material-ambient alpha * scene-ambient alpha; diffuse/specular/emissive never
     * contribute to alpha (PPSSPP Software/Lighting.cpp). With MATERIALUPDATE bit 0 the vertex
     * colour (including its alpha) substitutes for the ambient material colour. */
    int maa = (lc->mat_update & 1) ? va : (ge.material_alpha_set ? ge.material_alpha : 255);
    *la = clamp8((maa * ge.amb_alpha + 127) / 255);
    float mar, mag, mab, mdr, mdg, mdb, msr, msg, msb;
    if (lc->mat_update & 1) { mar=vrf; mag=vgf; mab=vbf; }
    else { mar=lc->mat_amb[0]; mag=lc->mat_amb[1]; mab=lc->mat_amb[2]; }
    if (lc->mat_update & 2) { mdr=vrf; mdg=vgf; mdb=vbf; }
    else { mdr=lc->mat_dif[0]; mdg=lc->mat_dif[1]; mdb=lc->mat_dif[2]; }
    if (lc->mat_update & 4) { msr=vrf; msg=vgf; msb=vbf; }
    else { msr=lc->mat_spe[0]; msg=lc->mat_spe[1]; msb=lc->mat_spe[2]; }

    float r = lc->emissive[0] + lc->amb[0]*mar;
    float g = lc->emissive[1] + lc->amb[1]*mag;
    float b = lc->emissive[2] + lc->amb[2]*mab;
    float hlr = 0.0f, hlg = 0.0f, hlb = 0.0f;
    float *sr = lc->separate ? &hlr : &r, *sg = lc->separate ? &hlg : &g, *sb = lc->separate ? &hlb : &b;

    for (int i = 0; i < 4; i++) {
        const LightConst *l = &lc->light[i];
        if (!l->on) continue;
        int comp = l->comp;
        float lx = l->lx, ly = l->ly, lz = l->lz;
        float att = 1.0f;
        if (l->type != 0) {  /* point/spot: light vector from vertex, distance attenuation */
            lx -= wx; ly -= wy; lz -= wz;
            float d2 = lx*lx + ly*ly + lz*lz;
            float d = sqrtf(d2);
            float den = ge.light_att[i][0] + ge.light_att[i][1]*d + ge.light_att[i][2]*d2;
            /* A negative sum gives no light (MEASURED, gpu/commands/light "Attenuation -1.0"). */
            att = den > 0.0f ? clampf01(1.0f/den) : den < 0.0f ? 0.0f : 1.0f;
            if (d > 0.0f) { lx/=d; ly/=d; lz/=d; }
            /* The cone of a spot light scales all of its light, the ambient part too (MEASURED,
             * gpu/commands/light "Spot *"). */
            if (l->spot) {
                const float c = lx*l->dir[0] + ly*l->dir[1] + lz*l->dir[2];
                att *= c >= l->spot_cut ? ge_light_pow(c, l->spot_exp) : 0.0f;
            }
        }
        float ndl = nx*lx + ny*ly + nz*lz;
        const int facing = ndl >= 0.0f;
        if (ndl < 0.0f) ndl = 0.0f;
        if (comp == 2 && !isnan(ndl)) ndl = ge_light_pow(ndl, lc->spec_exp);   /* powered diffuse */

        r += att*(l->acol[0]*mar + l->dcol[0]*mdr*ndl);
        g += att*(l->acol[1]*mag + l->dcol[1]*mdg*ndl);
        b += att*(l->acol[2]*mab + l->dcol[2]*mdb*ndl);

        /* Specular: the angle to the direction halfway between the light and the camera, for a
         * surface that does not face away from the light (at N.L = 0 it is still lit: MEASURED,
         * gpu/commands/light "Diffuse 0.0"). */
        if ((comp & 1) && facing) {
            if (light_specular_black(l, msr, msg, msb)) {
                g_ge_specular_skips++;
            } else {
                float hx=lx+lc->eye[0], hy=ly+lc->eye[1], hz=lz+lc->eye[2];
                float hd = sqrtf(hx*hx + hy*hy + hz*hz);
                float ndh = hd > 0.0f ? (nx*hx + ny*hy + nz*hz) / hd : 0.0f;
                float s = ge_light_pow(ndh, lc->spec_exp);
                *sr += att*l->scol[0]*msr*s;
                *sg += att*l->scol[1]*msg*s;
                *sb += att*l->scol[2]*msb*s;
            }
        }
    }
    int lit = isfinite(r) && isfinite(g) && isfinite(b);
    *highlight = 0u;
    if (lc->separate) {
        lit = lit && isfinite(hlr) && isfinite(hlg) && isfinite(hlb);
        *highlight = pack8888(clamp8((int)(hlr*255.0f + 0.5f)), clamp8((int)(hlg*255.0f + 0.5f)),
                              clamp8((int)(hlb*255.0f + 0.5f)), 0);
    }
    *lr = clamp8((int)(r*255.0f + 0.5f));
    *lg = clamp8((int)(g*255.0f + 0.5f));
    *lb = clamp8((int)(b*255.0f + 0.5f));
    return lit;
}

typedef struct {
    float x,y,z,nx,ny,nz,u,v;
    int r,g,b,a;
} ModelVtx;

/* SR_NOFOG / SR_NOLIGHT: diagnostic switches that turn fog or lighting off in the T&L. */
static int ge_env_nofog(void) {
    static int nofog = -1;
    if (nofog < 0) nofog = getenv("SR_NOFOG") ? 1 : 0;
    return nofog;
}
static int ge_env_nolight(void) {
    static int nolight = -1;
    if (nolight < 0) nolight = getenv("SR_NOLIGHT") ? 1 : 0;
    return nolight;
}

/* Decode morph targets first, then apply all active bone weights.  Patch tessellation consumes
 * these model-space values; doing either operation after tessellation changes the surface.
 * Flattened: every field reader, the per-vertex span check and the skinning products are
 * inlined here, so a vertex in plain RAM decodes without a call (a separate call per field and
 * per bone, each reloading the vertex's span, was about a fifth of the GE front end on a court
 * frame, #1296). The capture hooks, the profiling clock and the slow reads stay calls.
 * Inlining moves no value across a rounding: each field is the same conversion and product, and
 * no product of a reader feeds an addition, so a compiler that fuses a multiply into an add
 * fuses the same operations either way. sr_*_slow stay calls (noinline). */
__attribute__((flatten))
static void decode_model_vtx(uint32_t addr, const VFmt *vf, ModelVtx *m) {
    vtx_linear_begin(addr, vf);
    read_pos(addr,vf,&m->x,&m->y,&m->z);
    read_nrm(addr,vf,&m->nx,&m->ny,&m->nz);
    read_tc(addr,vf,&m->u,&m->v);
    read_color(addr,vf,&m->r,&m->g,&m->b,&m->a);
    float w[8];
    if (!vf->through && vf->w_n) read_weights(addr,vf,w);
    vtx_linear_end();
    if (!vf->through && vf->w_n) {
        float px=0,py=0,pz=0,nx=0,ny=0,nz=0;
        for (int i=0;i<vf->w_n;i++) {
            if (w[i]==0.0f) continue;
            float tx,ty,tz;
            mat43_mul(ge.bone+12*i,m->x,m->y,m->z,&tx,&ty,&tz);
            px+=tx*w[i]; py+=ty*w[i]; pz+=tz*w[i];
            mat33_mul(ge.bone+12*i,m->nx,m->ny,m->nz,&tx,&ty,&tz);
            nx+=tx*w[i]; ny+=ty*w[i]; nz+=tz*w[i];
        }
        m->x=px; m->y=py; m->z=pz; m->nx=nx; m->ny=ny; m->nz=nz;
    }
    if (s_primitive_profile_counting)
        primitive_profile_finish_fetch();
}

/* Transform a model-space vertex through the T&L pipeline and write screen-space result into *o.
 * Returns 0 if the vertex projects to non-positive clip w (behind the camera). */
/* Clip-space vertex: position before the perspective divide plus raw (un-premultiplied)
 * texel UV and lit color, so triangles crossing the near plane can be clipped with plain
 * linear interpolation and only then projected. The old pipeline rejected any vertex with
 * clipw <= 0, which discarded every triangle touching the camera plane — in close-up
 * scenes (the hangar floor/aircraft) that erased whole models. */
typedef struct {
    float cx, cy, cz, cw; float u, v; float fog; int r, g, b, a;
    /* Texture q and whether the coordinate is a projected one (GeVtx.proj): u and v are then not
     * divided by q yet. 1 and 0 otherwise. */
    float q; int proj;
    /* PSP primitive-acceptance flags (PPSSPP Clipper::ProcessTriangle / ClipToScreenInternal):
     * oor = projected screen coords outside the GE's 4096-grid; ozp/ozn = z/w beyond +-1. */
    int oor, ozp, ozn;
    /* Set when a clip position, a projected screen position or a lit colour channel is not
     * finite. Such a vertex has no defined rasterized result: every comparison in the
     * acceptance test below is false against NaN, so it would slip through as "inside" and
     * reach the rasterizer with NaN edge functions or a NaN pixel value (and the (int)
     * conversion of a NaN channel is host UB). The PSP's answer here is NOT_MEASURED
     * (docs/HARDWARE_ORACLE.md), so the GE fails closed and counts the primitive instead of
     * inventing screen coverage. Texcoords are deliberately NOT covered: a game may leave an
     * infinite texgen matrix in place to force a constant s/t, exactly as it may leave
     * infinite fog coefficients (see the fog guard above). */
    int nf;
    /* Projected screen-grid coords (pre-offset) kept for SR_RTRACE decision logging; only
     * meaningful when cw != 0. */
    float sx, sy, sz;
    /* The value `fog` was clamped from. Written, and read, only while a motion tap is set:
     * an in-between vertex needs the argument, because two clamped factors cannot say where
     * between them fog begins. */
    float fog_arg;
    uint32_t highlight;   /* GeVtx::highlight */
} CVtx;

/* The fog coefficients a vertex uses. Inf/NaN fog coefficients are VALID on the PSP: games
 * leave fog enabled but set fog-end to inf/nan to force a constant factor (PPSSPP
 * TransformUnit ComputeState, "required for Outrun to render proper skies"). Plain float math
 * turns these into NaN, which clampf01 passes through -> full fog -> solid fog-coloured
 * geometry. Returns 1 for a constant factor (*constant: 1 = no fog, 0 = full fog) or 2 for
 * the linear factor clampf01((cz + *end) * *slope). transform_model_vtx_clip and the TNL
 * offload's parameters (tnl_params) both use it, so the two cannot fog differently. */
static int ge_fog_coeffs(float *end, float *slope, float *constant) {
    float fend = ge.fog_end, fslope = ge.fog_slope;
    if (isinf(fend) || isnan(fend)) {
        int sign = signbit(fend) ? 1 : 0;
        if (signbit(fslope)) sign = !sign;   /* the multiply would flip it */
        if (fslope == 0.0f) sign = 1;        /* *0 clamps to zero regardless of sign */
        *constant = sign ? 0.0f : 1.0f;
        return 1;
    }
    if (isinf(fslope) || isnan(fslope))
        fslope = signbit(fslope) ? -262144.0f : 262144.0f;
    *end = fend;
    *slope = fslope;
    return 2;
}

/* The depth of a clip-space position under the viewport of now. */
static float clip_depth(const CVtx *v) {
    const float scale = decode_float24(ge.viewport_raw[2]), centre = decode_float24(ge.viewport_raw[5]);
    return g_ge_whole_depth ? ge_whole_depth(v->cz, v->cw, scale, centre) : ge_mapped_depth(v->cz, v->cw, scale, centre);
}

static void transform_model_vtx_clip(const ModelVtx *m, CVtx *o) {
    /* Every non-finite verdict below ORs into nf; the lighting pass runs first, so start
     * from a clean verdict. */
    o->nf = 0;
    int profile_phase = s_primitive_profile_current_phase;
    uint64_t transform_started = profile_phase == GE_PRIM_PROFILE_TRANSFORM
        ? SR_HOST_CLOCK() : 0;
    float mx=m->x, my=m->y, mz=m->z;

    /* World transform (model -> world) */
    float wx, wy, wz;
    mat43_mul(ge.world, mx, my, mz, &wx, &wy, &wz);

    /* View transform (world -> camera) */
    float cx, cy, cz;
    mat43_mul(ge.view, wx, wy, wz, &cx, &cy, &cz);

    /* Projection (camera -> clip). The divisor is the real clip-space w from the projection
     * matrix W row: perspective matrices (sceGumPerspective) have W row (0,0,-1,0), so
     * clipw == -cz; orthographic matrices have W row (0,0,0,1), so clipw == 1 and view
     * depth must NOT divide (hangar/menu 3D and overlay quads use ortho). */
    mat44_mul(ge.proj, cx, cy, cz, &o->cx, &o->cy, &o->cz, &o->cw);

    /* Fog factor from view-space depth: 1 = no fog, 0 = full fog (PPSSPP convention).
     * Linear in cz, so interpolating the factor across a clipped edge stays exact. */
    if (ge.fog_enable && !ge_env_nofog()) {
        /* Inf/NaN coefficients give a constant factor (ge_fog_coeffs). */
        float fend = 0.0f, fslope = 0.0f, fconst = 1.0f;
        if (ge_fog_coeffs(&fend, &fslope, &fconst) == 1) {
            o->fog = fconst;
            if (s_motion_tap) o->fog_arg = o->fog;   /* a constant factor is its own argument */
        } else {
            const float arg = (cz + fend) * fslope;
            o->fog = clampf01(arg);
            if (s_motion_tap) o->fog_arg = arg;
        }
    } else {
        o->fog = 1.0f;
        if (s_motion_tap) o->fog_arg = 1.0f;
    }

    /* Texcoords. Mode 0: vertex UVs with TEXSCALE/TEXOFFSET. Mode 1: texgen matrix applied
     * to a source picked by bits 8-9 (0=model position, 1=vertex uv, 2=normalized normal,
     * 3=raw normal); scale/offset are NOT applied in this mode (PPSSPP TransformUnit).
     * Mode 2: environment map from two lights, each its direction or, for a light with a
     * highlight, the direction halfway to the camera. Result is in texel units;
     * the 1/w premultiply for perspective-correct interpolation happens at projection. */
    float u, fv;
    o->q = 1.0f;
    o->proj = 0;
    uint32_t tmm = ge.tex_map_mode & 3;
    if (s_prim_uv.held) {
        u = s_prim_uv.u; fv = s_prim_uv.v;
        o->q = s_prim_uv.q; o->proj = s_prim_uv.proj;
    } else if (tmm == 1) {
        float sx, sy, sz2;
        switch ((ge.tex_map_mode >> 8) & 3) {
        case 0:  sx = mx; sy = my; sz2 = mz; break;
        case 1:  sx=m->u; sy=m->v; sz2=0.0f; break;
        default: {
            sx=m->nx; sy=m->ny; sz2=m->nz;
            if (((ge.tex_map_mode >> 8) & 3) == 2) {
                float nl = sqrtf(sx*sx + sy*sy + sz2*sz2);
                if (nl > 0.0f) { sx /= nl; sy /= nl; sz2 /= nl; }
            }
            break;
        }
        }
        float ts, tt, tq;
        mat43_mul(ge.tgen, sx, sy, sz2, &ts, &tt, &tq);
        /* q changes across a triangle, so s and t stay undivided here and each pixel divides them
         * (ge_tex_divide, #5673). A matrix whose q row gives 0 for every vertex keeps q = 1, as an
         * affine map that leaves the row unused: what a PSP draws then is unmeasured. An infinite or
         * NaN q (a game may force a constant s and t with one) is divided out here, since it cannot
         * be interpolated. */
        const int no_q = ge.tgen[2] == 0.0f && ge.tgen[5] == 0.0f && ge.tgen[11] == 0.0f &&
                         (((ge.tex_map_mode >> 8) & 3) == 1 || ge.tgen[8] == 0.0f);
        if (!no_q) {
            o->proj = 1;
            if (isfinite(tq)) o->q = tq;
            else { ts /= tq; tt /= tq; }
        }
        u  = ts * (float)ge.tex_w;
        fv = tt * (float)ge.tex_h;
    } else if (tmm == 2) {
        /* env map: s/t = (1 + dot(L, worldnormal)) / 2, L the normalized light position or, when
         * the light has a specular component, normalize(L + eye) (MEASURED: pspautotests
         * gpu/lighting/shademap, directional lights; lighting and the light may be off) */
        float nx2, ny2, nz2, wnx2, wny2, wnz2;
        nx2=m->nx; ny2=m->ny; nz2=m->nz;
        mat33_mul(ge.world, nx2, ny2, nz2, &wnx2, &wny2, &wnz2);
        float nl2 = sqrtf(wnx2*wnx2 + wny2*wny2 + wnz2*wnz2);
        if (nl2 > 0.0f) { wnx2 /= nl2; wny2 /= nl2; wnz2 /= nl2; }
        float st2[2];
        for (int li = 0; li < 2; li++) {
            int l = (int)((ge.tex_shade_ls >> (li * 8)) & 3);
            float lx = ge.light_pos[l][0], ly = ge.light_pos[l][1], lz = ge.light_pos[l][2];
            float ld = sqrtf(lx*lx + ly*ly + lz*lz);
            if (ld > 0.0f) { lx /= ld; ly /= ld; lz /= ld; }
            if (ge.light_type[l] & 1u) {
                lx += ge.view[2]; ly += ge.view[5]; lz += ge.view[8];
                ld = sqrtf(lx*lx + ly*ly + lz*lz);
                if (ld > 0.0f) { lx /= ld; ly /= ld; lz /= ld; }
            }
            st2[li] = (1.0f + (lx*wnx2 + ly*wny2 + lz*wnz2)) * 0.5f;
        }
        u  = st2[0] * (float)ge.tex_w;
        fv = st2[1] * (float)ge.tex_h;
    } else {
        u=m->u; fv=m->v;
        u  = (u  * ge.tex_scale_u + ge.tex_off_u) * (float)ge.tex_w;
        fv = (fv * ge.tex_scale_v + ge.tex_off_v) * (float)ge.tex_h;
    }
    o->u = u;
    o->v = fv;

    o->r=m->r; o->g=m->g; o->b=m->b; o->a=m->a;
    o->highlight = 0u;

    if (transform_started) {
        primitive_profile_end(GE_PRIM_PROFILE_TRANSFORM, transform_started);
        transform_started = 0;
    }

    if (ge.lighting_enable && !ge_env_nolight()) {
        uint64_t lighting_started = profile_phase == GE_PRIM_PROFILE_LIGHTING
            ? SR_HOST_CLOCK() : 0;
        float nx=m->nx, ny=m->ny, nz=m->nz;
        float wnx, wny, wnz;
        mat33_mul(ge.world, nx, ny, nz, &wnx, &wny, &wnz);
        float nl = sqrtf(wnx*wnx + wny*wny + wnz*wnz);
        if (nl > 0.0f) { wnx/=nl; wny/=nl; wnz/=nl; }
        if (!light_vertex(wx, wy, wz, wnx, wny, wnz, o->r, o->g, o->b, o->a,
                          &o->r, &o->g, &o->b, &o->a, &o->highlight))
            o->nf = 1;
        if (lighting_started)
            primitive_profile_end(GE_PRIM_PROFILE_LIGHTING, lighting_started);
    }

    /* PSP acceptance flags (PPSSPP ClipToScreenInternal + CheckOutsideZ). The hardware does
     * NOT rasterise primitives whose vertices leave the valid screen grid or the z range —
     * games count on this to hide effect passes and behind-camera geometry. */
    o->oor = o->ozp = o->ozn = 0;
    if (!(isfinite(o->cx) && isfinite(o->cy) && isfinite(o->cz) && isfinite(o->cw))) o->nf = 1;
    {
        const float zoutside = 1.000030517578125f;
        float zw = o->cz / o->cw;
        if (zw >= zoutside) o->ozp = 1;
        else if (-zw >= zoutside) o->ozn = 1;
        float sx = o->cx * decode_float24(ge.viewport_raw[0]) / o->cw + decode_float24(ge.viewport_raw[3]);
        float sy = o->cy * decode_float24(ge.viewport_raw[1]) / o->cw + decode_float24(ge.viewport_raw[4]);
        float sz = clip_depth(o);
        o->sx = sx; o->sy = sy; o->sz = sz;
        if (!(isfinite(sx) && isfinite(sy) && isfinite(sz))) o->nf = 1;
        const float SB = 4095.0f + 15.5f / 16.0f;
        if (ge.depth_clip) {
            /* A corner exactly on the near plane counts as in front of it (#5691). */
            if (o->cz >= -o->cw && (sx >= SB || sy >= SB || sx < 0.0f || sy < 0.0f)) o->oor = 1;
        } else {
            if (sx > SB || sy >= SB || sx < 0.0f || sy < 0.0f || sz < 0.0f || sz >= 65536.0f) o->oor = 1;
        }
    }
}

static void transform_vtx_clip(uint32_t addr, const VFmt *vf, CVtx *o) {
    int profile_phase = s_primitive_profile_counting ? s_primitive_profile_pending_phase : -1;
    ModelVtx m;
    if (s_primitive_profile_counting) {
        s_cpu_profile_stats.primitive_profile_actual_decoded_vertices++;
        s_cpu_profile_stats.primitive_profile_actual_transformed_vertices++;
    }
    decode_model_vtx(addr,vf,&m);
    /* decode_model_vtx closes the fetch/decode timer.  The other sampled
     * phases cover only the transform routine below. */
    if (s_primitive_profile_counting)
        s_primitive_profile_current_phase = profile_phase;
    transform_model_vtx_clip(&m,o);
    if (s_primitive_profile_counting) {
        s_primitive_profile_current_phase = -1;
        primitive_profile_clear_vertex_pending();
    }
}

/* Per-draw transformed-vertex cache for draw_prim_xform_triangles. transform_vtx_clip is a
 * pure function of the vertex bytes at its address, the vertex format and the GE state. The
 * format and the state do not change within one draw, and no guest code runs during a draw,
 * but the draw's own pixels are written to its colour target, so a vertex under that target
 * can change mid-draw. Depth surfaces are VRAM only (ge_zbuf_layout_valid). So a vertex is
 * cached only when it lies wholly in plain RAM (ge_ram_span) and the draw's colour target is
 * in VRAM; a vertex in VRAM, or any vertex of a draw that renders to RAM, is transformed every
 * time, with no lookup and no store, and counted as a bypass. For a cached vertex, a CVtx
 * stored for its address earlier in the same draw is bit-identical to transforming that
 * address again.
 * Indexed meshes share vertices between triangles and every fan shares its first vertex, so
 * most of those transforms repeat. A non-indexed list, and a non-indexed strip that keeps its
 * rolling pair, never use one address twice: those draws skip the cache (and its counters).
 * A hit takes itself out of the sparse profile's eligible populations (fetch/decode,
 * transform, lighting), because it does none of that work; the index read before a miss is
 * outside the miss's fetch/decode sample.
 *
 * The table is direct mapped and keyed by the vertex address alone: an entry hits only when its
 * full address matches and it was written in the current draw. Shift successive blocks of
 * 256 by 13 slots. Rows 256 and 272 apart then land 13 and 29 slots apart (#6164).
 * Each draw takes a new epoch, so no entry survives into the next draw, even at the
 * same address. SR_GE_VERTEX_CACHE_DISABLE (nonzero) turns the cache off.
 *
 * SR_GE_VERTEX_CACHE_MUTANT (ge-vertex-cache-mutants only; never in a product build) breaks
 * the cache: 1 never starts a new epoch, 2 does not check the address, 3 caches vertices
 * outside plain RAM, 4 caches vertices while the colour target is in RAM, 5 caches vertices
 * while a VRAM colour target's last rows reach main RAM. */
#ifndef SR_GE_VERTEX_CACHE_MUTANT
#define SR_GE_VERTEX_CACHE_MUTANT 0
#endif
enum { GE_VERTEX_CACHE_ENTRIES = 256 };
typedef struct {
    uint32_t addr;
    uint32_t epoch;   /* 0: never written */
    CVtx v;
} GeVertexCacheEntry;
static GeVertexCacheEntry s_vertex_cache[GE_VERTEX_CACHE_ENTRIES];
static uint32_t s_vertex_cache_epoch;
static int s_vertex_cache_on = -1;
/* This draw: 0 no cache (off, or no address repeats), 1 bypass every vertex (colour target
 * outside VRAM), 2 cache plain-RAM vertices. Set by vertex_cache_begin_draw. */
static int s_vertex_cache_draw;
unsigned long g_ge_vertex_cache_hits, g_ge_vertex_cache_misses, g_ge_vertex_cache_bypasses;

static int vertex_cache_enabled(void) {
    if (s_vertex_cache_on < 0) {
        const char *disable = getenv("SR_GE_VERTEX_CACHE_DISABLE");
        s_vertex_cache_on = !(disable && disable[0] && strcmp(disable, "0") != 0);
    }
    return s_vertex_cache_on &&
           !(sr_perf_windows_enabled && sr_perf_window_skips_vertex_cache());
}

void ge_vertex_cache_reload_env(void) {
    s_vertex_cache_on = -1;
}

/* Start one draw: every entry of earlier draws becomes stale. `repeats`: the draw can use
 * one address twice (indexed, a fan, or a strip without its rolling pair). */
static void vertex_cache_begin_draw(int repeats) {
#if SR_GE_VERTEX_CACHE_MUTANT != 1
    if (++s_vertex_cache_epoch == 0u) {   /* wrapped: no stale entry may carry the new epoch */
        memset(s_vertex_cache, 0, sizeof s_vertex_cache);
        s_vertex_cache_epoch = 1u;
    }
#endif
    if (repeats && sr_perf_windows_enabled) sr_perf_window_note_ge_draw();
    if (!vertex_cache_enabled() || !repeats) {
        s_vertex_cache_draw = 0;
        return;
    }
#if SR_GE_VERTEX_CACHE_MUTANT != 4
    /* The software rasterizer writes the colour target during the draw (ge_fb_store); in
     * RAM it may overlap the vertices, which are cached only in plain RAM. A target in the
     * VRAM window must also end below main RAM: pixels reach column 1023 of row 271 at most
     * (pixel_in_bounds, region_move), and a garbage width could carry the last rows to
     * SR_RAM_BASE. */
    uint32_t fb = ge_fb_addr();
    uint64_t stride = ge.fbw ? ge.fbw : 512u;
    uint64_t fb_end = (uint64_t)fb + (271u * stride + 1024u) * ((ge.fbfmt & 3) == 3 ? 4u : 2u);
#if SR_GE_VERTEX_CACHE_MUTANT == 5
    fb_end = SR_RAM_BASE;
#endif
    if ((fb & 0x0F000000u) != 0x04000000u || fb_end > SR_RAM_BASE) {
        s_vertex_cache_draw = 1;
        return;
    }
#endif
    s_vertex_cache_draw = 2;
}

/* transform_vtx_clip of the draw's vertex i, through the cache. A miss claims the sparse
 * profile slot and transforms, as prim_vtx_addr + transform_vtx_clip do; a hit decodes and
 * transforms nothing, so the profile's actual decoded and transformed counts drop by its
 * vertex_cache_hits. */
static void transform_vtx_clip_cached(uint32_t vbase, uint32_t ibase, int idxfmt, int i,
                                      const VFmt *vf, CVtx *o) {
    if (!s_vertex_cache_draw) {
        transform_vtx_clip(prim_vtx_addr(vbase, ibase, idxfmt, i, vf->stride), vf, o);
        return;
    }
    uint32_t vi = idxfmt ? index_value(ibase, idxfmt, i) : (uint32_t)i;
    uint32_t addr = vbase + vi * (uint32_t)vf->stride;
#if SR_GE_VERTEX_CACHE_MUTANT != 3
    int cacheable = ge_ram_span(addr, (uint32_t)vf->stride) != NULL;
#else
    int cacheable = 1;
#endif
    if (s_vertex_cache_draw == 1 || !cacheable) {
        /* A draw rendering to RAM, or a vertex not in plain RAM (VRAM, which this draw's own
         * pixels may rewrite, or a span the capture path reads): transform it every time,
         * with no lookup and no store. */
        g_ge_vertex_cache_bypasses++;
        primitive_profile_begin_vertex();
        transform_vtx_clip(addr, vf, o);
        return;
    }
    uint32_t slot = vi + 13u * (vi >> 8);
    GeVertexCacheEntry *e = &s_vertex_cache[slot & (GE_VERTEX_CACHE_ENTRIES - 1u)];
    if (e->epoch == s_vertex_cache_epoch
#if SR_GE_VERTEX_CACHE_MUTANT != 2
        && e->addr == addr
#endif
        ) {
        *o = e->v;
        g_ge_vertex_cache_hits++;
        if (s_primitive_profile_counting) {
            /* primitive_profile_note_draw counted this use as eligible for each phase; a hit
             * does none of them, and the samples come from the misses alone. */
            s_cpu_profile_stats.primitive_profile_vertex_cache_hits++;
            s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE]--;
            s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_TRANSFORM]--;
            if (ge.lighting_enable)
                s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING]--;
        }
        return;
    }
    g_ge_vertex_cache_misses++;
    primitive_profile_begin_vertex();
    transform_vtx_clip(addr, vf, o);
    e->addr = addr;
    e->epoch = s_vertex_cache_epoch;
    e->v = *o;
}

/* A corner is projected when its clip-space w is above this. A PSP draws corners whose w is
 * positive and 0.001 or less when they lie in front of the near plane (#5691, recorded by
 * pspautotests tests/gpu/clipping/homogeneous), so the bound is only the smallest w whose 1/w is
 * finite. tri_projectable has the triangles with a negative w. */
#define NEAR_W FLT_MIN

/* Perspective divide + viewport: clip-space vertex (cw past NEAR_W, of either sign) -> screen
 * vertex. Inline so corners and line ends discard the x and y they replace. */
static inline __attribute__((always_inline)) void project_cvtx(const CVtx *c, Vtx *o) {
    float inv_w = 1.0f / c->cw;
    float ndcx = c->cx * inv_w, ndcy = c->cy * inv_w;

    float vp_xs = decode_float24(ge.viewport_raw[0]);
    float vp_ys = decode_float24(ge.viewport_raw[1]);
    float vp_xc = decode_float24(ge.viewport_raw[3]);
    float vp_yc = decode_float24(ge.viewport_raw[4]);
    float off_x = (float)(ge.offsetx & 0xFFFF) / 16.0f;
    float off_y = (float)(ge.offsety & 0xFFFF) / 16.0f;

    o->x  = ndcx * vp_xs + vp_xc - off_x;
    o->y  = ndcy * vp_ys + vp_yc - off_y;
    float sz = c->sz;
    o->z  = sz < 0.0f ? 0.0f : sz > 65535.0f ? 65535.0f : sz;
    o->rw = inv_w;          /* 1/clipw for perspective-correct UV interpolation */
    o->u  = c->u * inv_w;
    o->v  = c->v * inv_w;
    o->proj = c->proj;
    o->rq = c->q * inv_w;
    o->fog = c->fog;
    o->r = c->r; o->g = c->g; o->b = c->b; o->a = c->a;
    o->highlight = c->highlight;
}

/* project_cvtx for the corner of a triangle or sprite: it goes where a PSP puts it (ge_shared.h, ge_corner_rw and
 * line_end_grid). Points keep project_cvtx; the ends of a line have project_line_cvtx. */
static void project_corner_cvtx(const CVtx *c, Vtx *o) {
    project_cvtx(c, o);
    const float rw = ge_corner_rw(c->cw);
    o->x = ge_corner_axis(c->cx, rw, decode_float24(ge.viewport_raw[0]), decode_float24(ge.viewport_raw[3])) -
           (float)(ge.offsetx & 0xFFFF) / 16.0f;
    o->y = ge_corner_axis(c->cy, rw, decode_float24(ge.viewport_raw[1]), decode_float24(ge.viewport_raw[4])) -
           (float)(ge.offsety & 0xFFFF) / 16.0f;
}

/* Where a PSP puts the end of a transform-mode line (ge_shared.h, line_end_grid).
 * Measured for lines (PSP-GE-FAMILY-002, #5777) with centres 2048 and 3832 only: 33 lines of 58 to 3760
 * pixels, 18 of them with ends off the grid, half of those drawn from the other end; rounding to the nearest
 * or the lower sixteenth misses up to six pixels of a line. For a centre below 2048 the rule is carried over
 * from triangles and sprites (PSP-GE-FAMILY-003, centres 1000, 2048 and 3000); no line was measured there.
 * The position is multiplied by the scale before the divide by w, as in transform_model_vtx_clip's range check:
 * times 1/w, or divided first, an end exactly on a pixel row can come out one float step short, and the cut
 * makes a whole sixteenth of it. What a PSP does with w other than 1 is not measured. */
static void project_line_cvtx(const CVtx *c, Vtx *o) {
    project_cvtx(c, o);
    o->x = line_end_grid(c->cx * decode_float24(ge.viewport_raw[0]) / c->cw, decode_float24(ge.viewport_raw[3])) -
           (float)(ge.offsetx & 0xFFFF) / 16.0f;
    o->y = line_end_grid(c->cy * decode_float24(ge.viewport_raw[1]) / c->cw, decode_float24(ge.viewport_raw[4])) -
           (float)(ge.offsety & 0xFFFF) / 16.0f;
}

/* ---- render-state motion tap (#2081): what the sites hand to the listener -----------------
 * Each helper runs only behind a test of s_motion_tap and only copies values out. */

static void motion_tap_cvtx(const CVtx *c, GeMotionVtx *o) {
    o->clip[0] = c->cx; o->clip[1] = c->cy; o->clip[2] = c->cz; o->clip[3] = c->cw;
    o->u = c->u; o->v = c->v;
    o->fog_arg = c->fog_arg;
    o->r = c->r; o->g = c->g; o->b = c->b; o->a = c->a;
}

/* A through-mode vertex is already a screen position: it stands in for the clip position with
 * w = 1, and its fog factor (always 1) for the argument. */
static void motion_tap_vtx(const Vtx *v, GeMotionVtx *o) {
    o->clip[0] = v->x; o->clip[1] = v->y; o->clip[2] = v->z; o->clip[3] = 1.0f;
    o->u = v->u; o->v = v->v;
    o->fog_arg = v->fog;
    o->r = v->r; o->g = v->g; o->b = v->b; o->a = v->a;
}

/* Whether the triangle ending at PRIM position i is submitted with its first two vertices
 * swapped: the cull rule of draw_prim_through and draw_prim_xform_triangles. */
static int motion_tap_swapped(int type, int i) {
    return ge.cull_enable && !ge.clear && (((ge.cull & 1) == 0) ^ ((type == 4) ? (i & 1) : 0));
}

/* v[] is in submission order already; the positions follow it. */
static void motion_tap_tri(int type, int i, int i0, int i1, int i2, const GeMotionVtx *v, int decision) {
    const int swapped = motion_tap_swapped(type, i);
    const uint16_t pos[3] = { (uint16_t)(swapped ? i1 : i0), (uint16_t)(swapped ? i0 : i1), (uint16_t)i2 };
    s_motion_tap->tri(s_motion_tap->user, pos, v, decision);
}

static void motion_tap_tri_clip(int type, int i, int i0, int i1, int i2, const CVtx *cv, int decision) {
    GeMotionVtx v[3];
    for (int k = 0; k < 3; k++) motion_tap_cvtx(&cv[k], &v[k]);
    motion_tap_tri(type, i, i0, i1, i2, v, decision);
}

static void motion_tap_tri_through(int type, int i, int i0, int i1, int i2,
                                   const Vtx *a, const Vtx *b, const Vtx *c) {
    GeMotionVtx v[3];
    motion_tap_vtx(a, &v[0]); motion_tap_vtx(b, &v[1]); motion_tap_vtx(c, &v[2]);
    motion_tap_tri(type, i, i0, i1, i2, v, GE_MOTION_DRAW);
}

static void motion_tap_sprite_through(int i, const Vtx *p0, const Vtx *p1) {
    const uint16_t pos[2] = { (uint16_t)(i - 1), (uint16_t)i };
    GeMotionVtx v[2];
    motion_tap_vtx(p0, &v[0]); motion_tap_vtx(p1, &v[1]);
    s_motion_tap->sprite(s_motion_tap->user, pos, v, 2, GE_MOTION_DRAW);
}

/* The corners project_point_vtx was given for the transform-mode sprite being assembled (its
 * Vtx result is already projected). A PRIM starts with none; a sprite uses up its own. */
static GeMotionVtx s_motion_corner[2];
static unsigned s_motion_corners;

static void motion_tap_sprite_clip(int i, int decision) {
    const uint16_t pos[2] = { (uint16_t)(i - 1), (uint16_t)i };
    s_motion_tap->sprite(s_motion_tap->user, pos, s_motion_corner, (int)s_motion_corners, decision);
    s_motion_corners = 0;
}

/* pspautotests gpu/clipping/xycull. Only a plane shared by every corner
 * rejects the shape, even with depth clipping off. Mixed signs of w were
 * not measured here and keep the homogeneous test below. */
static unsigned outside_xy(const CVtx *c) {
    if (c->cw <= 0) return 0;
    return (c->cx < -c->cw) | ((c->cx > c->cw) << 1) |
           ((c->cy < -c->cw) << 2) | ((c->cy > c->cw) << 3);
}

/* A sprite tests its shared planes after both corners have projected. */
static int project_point_vtx(const CVtx *c, int corner, Vtx *o, unsigned *planes) {
    if (s_motion_tap) motion_tap_cvtx(c, &s_motion_corner[s_motion_corners++ & 1u]);
    /* Fail closed on a non-finite position (see CVtx::nf): the tests below all compare false
     * against NaN, so a NaN point or sprite corner would project to a NaN rect. */
    if (c->nf) {
        if (s_primitive_profile_counting) s_cpu_profile_stats.primitive_profile_vertex_rejects++;
        s_stat.nonfinite++; return 0;
    }
    if (c->cw <= NEAR_W) {
        if (s_primitive_profile_counting) s_cpu_profile_stats.primitive_profile_vertex_rejects++;
        s_stat.nearclip++; return 0;
    }
    /* PSP point/sprite acceptance: out-of-range or out-of-z vertices are dropped whole
     * (PPSSPP Clipper::ProcessRect / ProcessPoint; rects do not clip against any plane). */
    *planes &= outside_xy(c);
    if (c->oor || (!corner && *planes)) {
        if (s_primitive_profile_counting) s_cpu_profile_stats.primitive_profile_vertex_rejects++;
        s_stat.nearclip++; return 0;
    }
    if (!ge.depth_clip && (c->ozp || c->ozn)) {
        if (s_primitive_profile_counting) s_cpu_profile_stats.primitive_profile_vertex_rejects++;
        s_stat.nearclip++; return 0;
    }
    if (corner) project_corner_cvtx(c, o); else project_cvtx(c, o);
    return 1;
}

/* BOUNDINGBOX (0x07): does the box submitted in the current vertex format possibly reach
 * the screen?  Returns 0 (not visible: BJUMP takes its branch) or 1 (visible: BJUMP falls
 * through and the object's commands run).
 *
 * Contract (PSPSDK pspgu.h and the sceGuBeginObject/sceGuEndObject sources): the list sets
 * VERTEXTYPE and VADDR (and IADDR for an indexed box), issues BOUNDINGBOX with the vertex
 * count, then a BASE/BJUMP pair that sceGuEndObject points past the object's commands.  The
 * documented outcome is that the object is skipped when none of the submitted vertices lies
 * inside the scissor region.
 *
 * Implemented: every row of two public PSP recordings, pspautotests gpu/bounding count.expected
 * and planes.expected (#5778).  The box is not visible when
 *   - the count is 0 (only its low 16 bits count, so 0x10000 is 0 too);
 *   - every tested vertex projects (clip w > 0) strictly beyond the same scissor edge, with a
 *     one-pixel guard because the rasterizer's rounding at that edge is unmeasured;
 *   - clipping (0x1C) is on and every tested vertex lies past the same near or far plane
 *     (z < -w or z > w).  A box behind the camera (w <= 0) is one of these: the recorded vertices
 *     with w = -0.01 and w = -0.0 lie past z > w, and a perspective puts such a box past the near
 *     plane.  With clipping off a box past the near or far plane is visible.
 * Up to 0x100 vertices are all tested.  Of more, only the 0x100 before the last 0x100 decide, or
 * as many of them as there are: the first one alone for 0x101.  That one rule gives every recorded
 * row, at the counts 0x101, 0x1000, 0x2000 and 0xFFFF; for the counts between them it is inferred.
 *
 * The vertices go through the same decode (morph, skinning) and world/view/projection/viewport
 * transform as a draw, and through the index buffer when the vertex type has one.  The
 * result is state of its own: the scissor is only read, and neither scissor nor region
 * fragment clipping is changed by the test.
 *
 * UNMEASURED, so resolved as "visible" (the commands run, as before BJUMP was emulated):
 * a box with no vertex inside the view that is not wholly beyond one edge or plane (for example
 * a box enclosing the view), a box behind the camera with clipping off, a non-finite vertex, the
 * drawing region, through-mode vertex types (a zero count included) and a vertex or index span
 * outside guest memory.
 *
 * The command uses up its vertices as a draw does, whatever the answer (ge_advance_vertices). */
#define GE_BBOX_GUARD_PX 1.0f

/* PRIM and BOUNDINGBOX leave VADDR behind the vertices they used, or IADDR behind the indices of an
 * indexed draw, so the next command goes on from there. PSP recording for BOUNDINGBOX: pspautotests
 * gpu/bounding/vertexaddr.expected (#5690). */
static void ge_advance_vertices(uint32_t count) {
    VFmt vf;
    decode_vtype(ge.vtype, &vf);
    const uint32_t idxfmt = (ge.vtype >> 11) & 3u;
    if (idxfmt) ge.iaddr += count << (idxfmt - 1u);
    else        ge.vaddr += count * (uint32_t)vf.stride;
}

static int ge_bounding_box_visible(uint32_t count) {
    VFmt vf;
    decode_vtype(ge.vtype, &vf);
    if (vf.through) return 1;
    if (count == 0u) return 0;
    int idxfmt = (int)((ge.vtype >> 11) & 3u);
    uint32_t stride = (uint32_t)vf.stride;
    static unsigned s_bbox_span_reports;   /* each refusal is reported, at most 8 times */
    if (idxfmt && !sr_inrange_n(ge.iaddr, count << (idxfmt - 1))) {
        if (s_bbox_span_reports++ < 8u)
            fprintf(stderr, "GE BOUNDINGBOX: index span iaddr=0x%08" PRIx32 " count=%" PRIu32
                    " outside guest memory, box treated as visible\n", ge.iaddr, count);
        return 1;
    }
    float vp_xs = decode_float24(ge.viewport_raw[0]), vp_ys = decode_float24(ge.viewport_raw[1]);
    float vp_xc = decode_float24(ge.viewport_raw[3]), vp_yc = decode_float24(ge.viewport_raw[4]);
    float off_x = (float)(ge.offsetx & 0xFFFF) / 16.0f, off_y = (float)(ge.offsety & 0xFFFF) / 16.0f;
    /* Pixel (x, y) is inside when scis_x1 <= x <= x2 and scis_y1 <= y <= y2, the scissor's own end. */
    float left = (float)ge.scis_x1 - GE_BBOX_GUARD_PX;
    float right = (float)(s_scissor_end & 0x3FFu) + 1.0f + GE_BBOX_GUARD_PX;
    float top = (float)ge.scis_y1 - GE_BBOX_GUARD_PX;
    float bottom = (float)((s_scissor_end >> 10) & 0x3FFu) + 1.0f + GE_BBOX_GUARD_PX;
    /* The vertices that decide: all of up to 0x100, else those from count - 0x200 to count - 0x101. */
    const uint32_t first = count > 0x200u ? count - 0x200u : 0u;
    const uint32_t end = count > 0x100u ? count - 0x100u : count;
    unsigned beyond_all = 0x3Fu;   /* edges and planes every vertex so far lies beyond */
    for (uint32_t i = first; i < end && beyond_all; i++) {
        uint32_t vi = idxfmt ? index_value(ge.iaddr, idxfmt, (int)i) : i;
        uint32_t addr = ge.vaddr + vi * stride;
        if (!sr_inrange_n(addr, stride)) {
            if (s_bbox_span_reports++ < 8u)
                fprintf(stderr, "GE BOUNDINGBOX: vertex 0x%08" PRIx32 " (index %" PRIu32
                        ") outside guest memory, box treated as visible\n", addr, vi);
            return 1;
        }
        ModelVtx m;
        decode_model_vtx(addr, &vf, &m);
        float wx, wy, wz, ex, ey, ez, cx, cy, cz, cw;
        mat43_mul(ge.world, m.x, m.y, m.z, &wx, &wy, &wz);
        mat43_mul(ge.view, wx, wy, wz, &ex, &ey, &ez);
        mat44_mul(ge.proj, ex, ey, ez, &cx, &cy, &cz, &cw);
        if (!(isfinite(cx) && isfinite(cy) && isfinite(cz) && isfinite(cw))) return 1;
        unsigned beyond = 0u;
        if (ge.depth_clip) {
            /* The margin by which a drawn vertex counts as past a plane (CVtx::ozp, ozn). */
            const float margin = fabsf(cw) * (1.0f / 32768.0f);
            beyond |= (cz + cw < -margin ? 0x10u : 0u) | (cz - cw > margin ? 0x20u : 0u);
        }
        if (cw > 0.0f) {   /* behind the camera there is no place on the screen */
            float sx = cx / cw * vp_xs + vp_xc - off_x;
            float sy = cy / cw * vp_ys + vp_yc - off_y;
            if (!isfinite(sx) || !isfinite(sy)) return 1;
            beyond |= (sx < left ? 1u : 0u) | (sx >= right ? 2u : 0u) |
                      (sy < top ? 4u : 0u) | (sy >= bottom ? 8u : 0u);
        }
        beyond_all &= beyond;
    }
    return beyond_all == 0u;
}

static void clip_lerp_cvtx(const CVtx *a, const CVtx *b, float t, CVtx *o) {
    o->cx = a->cx + (b->cx - a->cx) * t;
    o->cy = a->cy + (b->cy - a->cy) * t;
    o->cz = a->cz + (b->cz - a->cz) * t;
    o->cw = a->cw + (b->cw - a->cw) * t;
    o->u  = a->u + (b->u - a->u) * t;
    o->v  = a->v + (b->v - a->v) * t;
    o->q  = a->q + (b->q - a->q) * t;
    o->proj = a->proj;
    o->fog = a->fog + (b->fog - a->fog) * t;
    /* The colour is truncated, not its difference: half way between ff and 00 a PSP gives 7f from
     * either end (PSP-GE-FAMILY-002 cut-n-*, #5718: flat triangles, r, g and b). Smooth shading, the
     * alpha and a cut line, which come through here too, are not measured and take the same rule. */
    o->r = (int)((float)a->r + (float)(b->r - a->r) * t);
    o->g = (int)((float)a->g + (float)(b->g - a->g) * t);
    o->b = (int)((float)a->b + (float)(b->b - a->b) * t);
    o->a = (int)((float)a->a + (float)(b->a - a->a) * t);
    o->highlight = ge_highlight_lerp(a->highlight, b->highlight, t);
    /* oor=2 marks a vertex CREATED by the near clip: PPSSPP's clip_interpolate re-projects
     * such vertices and re-checks the screen-grid range (clip_vtx_out_of_range below). */
    o->oor = 2; o->ozp = o->ozn = 0;
    /* A clip-created vertex inherits finiteness from two finite endpoints unless the
     * interpolation itself overflowed; keep the fail-closed verdict honest either way. */
    o->nf = !(isfinite(o->cx) && isfinite(o->cy) && isfinite(o->cz) && isfinite(o->cw));
    o->sx = o->sy = o->sz = 0.0f;
}

/* PPSSPP Clipper clip_interpolate + ClipToScreenInternal<.., alwaysCheckRange=true>: a vertex
 * produced by the near-z clip is re-projected, and if its screen position leaves the 4096
 * grid the vertex is poisoned (screenpos = 0x7FFFFFFF) — every sub-triangle that references
 * it is discarded (Clipper.cpp ProcessTriangle line ~406). Without this, clipped fans from
 * geometry crossing the camera rasterize as huge wedges at z≈nearest, which then z-reject
 * everything drawn after them (bright background triangles punching through models). */
static int clip_vtx_out_of_range(CVtx *v) {
    if (v->oor != 2) return 0;        /* original vertex: transform-time verdict already passed */
    if (v->cw <= NEAR_W) return 1;    /* w ~ 0: projection blows up (PPSSPP gets inf coords) */
    float sx = v->cx * decode_float24(ge.viewport_raw[0]) / v->cw + decode_float24(ge.viewport_raw[3]);
    float sy = v->cy * decode_float24(ge.viewport_raw[1]) / v->cw + decode_float24(ge.viewport_raw[4]);
    float sz = clip_depth(v);
    v->sx = sx; v->sy = sy; v->sz = sz;
    const float SB = 4095.0f + 15.5f / 16.0f;
    if (ge.depth_clip)
        return sx >= SB || sy >= SB || sx < 0.0f || sy < 0.0f;
    return sx > SB || sy >= SB || sx < 0.0f || sy < 0.0f || sz < 0.0f || sz >= 65536.0f;
}

/* Signed distance to the PSP's only clip plane: z >= -w (ndc z = -1). The PSP clips against
 * negative Z only, regardless of viewport (PPSSPP Clipper CLIP_POLY(CLIP_NEG_Z_BIT,0,0,1,1)). */
static float clip_d_nearz(const CVtx *v) { return v->cz + v->cw; }

/* Whether a triangle is drawn whole by its mapped depth alone. With clipping off (0x1C) nothing is
 * cut, and a corner past the near or far plane drops the triangle only when its mapped depth
 * leaves 0..65535 (CVtx::oor) or when all three lie past the same plane: cells nf-near1, nf-far1,
 * nf-near3, nf-far3 and their -z forms of PSP-GE-FAMILY-001 (#5717). They have w = 1. A corner with
 * no positive w is not measured and keeps the plane test. */
static int tri_unclipped(const CVtx cv[3]) {
    return !ge.depth_clip && cv[0].cw > NEAR_W && cv[1].cw > NEAR_W && cv[2].cw > NEAR_W;
}

/* Whether a triangle with no corner behind the near plane can be projected. A PSP also draws one
 * whose corners mix positive and negative w, each corner where its own w puts it, and draws none
 * whose three w are all negative (#5691, recorded by pspautotests tests/gpu/clipping/homogeneous);
 * the callers drop the latter first. That tells which pixels are covered. 1/w passes through 0
 * inside such a triangle, and which texel a PSP reads there is not known, so a textured one is
 * still not drawn. */
static int tri_projectable(const CVtx cv[3]) {
    if (cv[0].cw > NEAR_W && cv[1].cw > NEAR_W && cv[2].cw > NEAR_W) return 1;
    if (ge.tex_enable && !ge.clear) return 0;
    return fabsf(cv[0].cw) > NEAR_W && fabsf(cv[1].cw) > NEAR_W && fabsf(cv[2].cw) > NEAR_W;
}

/* Sutherland–Hodgman against z >= -w. in[] has n vertices (a triangle);
 * out[] receives up to n+1. Returns the clipped vertex count (0 if fully behind). */
static int clip_poly_near(const CVtx *in, int n, CVtx *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const CVtx *A = &in[i], *B = &in[(i + 1) % n];
        float da = clip_d_nearz(A), db = clip_d_nearz(B);
        int ain = da >= 0.0f, bin = db >= 0.0f;
        if (ain) out[m++] = *A;
        if (ain != bin) {
            float t = da / (da - db);
            clip_lerp_cvtx(A, B, t, &out[m++]);
        }
    }
    return m;
}

/* Clips a triangle the near plane cuts and names the triangles a PSP makes of it, as indices into
 * out[], the corner whose colour flat shading takes last. cv[] is in the rasterizer's order: with
 * `swapped` the cull rule has exchanged its first two corners. That exchange is this renderer's, so
 * it is undone for the cut and made again in each piece: turning culling on recolours nothing.
 * In the submitted outline P is the last visible corner before it leaves, L the point where it
 * leaves and E the one where it comes back. (E, P, L) is drawn first, in L's colour; with two
 * visible corners the other one, Q, gives (Q, P, E) in E's colour, so the split runs along P-E.
 * PSP-GE-FAMILY-002 (#5718, #5717) measured one corner past the plane, each of the three in turn,
 * and two corners, each pair in turn, with culling off; a cut with culling on, or in a strip, is
 * not measured. Returns the number of corners in out[]; *tris is 0 to 2. */
static int clip_near_tris(const CVtx cv[3], int swapped, CVtx out[4], int tri[2][3], int *tris) {
    const CVtx in[3] = { cv[swapped ? 1 : 0], cv[swapped ? 0 : 1], cv[2] };
    const int m = clip_poly_near(in, 3, out);
    *tris = 0;
    if (m < 3) return m;
    int at = 0, leave = -1, enter = -1, before = -1;
    for (int i = 0; i < 3; i++) {       /* the walk of clip_poly_near */
        const int ain = clip_d_nearz(&in[i]) >= 0.0f, bin = clip_d_nearz(&in[(i + 1) % 3]) >= 0.0f;
        if (ain) at++;
        if (ain && !bin) { before = at - 1; leave = at++; }
        else if (!ain && bin) enter = at++;
    }
    if (leave < 0 || enter < 0) return m;
    const int a = swapped ? 1 : 0, b = 1 - a;
    tri[0][a] = enter; tri[0][b] = before; tri[0][2] = leave;
    *tris = 1;
    if (m == 3) return m;
    tri[1][a] = 6 - enter - before - leave; tri[1][b] = before; tri[1][2] = enter;
    *tris = 2;
    return m;
}

static int s_gelog = -1;
static int s_gewatch = -1, s_gewatch_after = -1, s_gewatch_limit = -1;
static int s_ge_arm_rect = -1;
static int s_ge_arm_x0, s_ge_arm_y0, s_ge_arm_x1, s_ge_arm_y1;

/* Bridge a decoded GE primitive back to its guest producer without pausing the
 * runtime. Once a requested through-sprite rectangle is observed, watch both
 * source vertex records for later writes. Repeated addresses are deduplicated by
 * sr_add_mem_watch(); rotating arenas can arm up to the shared watch-table limit. */
static void ge_arm_rect_maybe(int xa, int ya, int xb, int yb,
                              uint32_t va0, uint32_t va1, uint32_t stride,
                              uint32_t xoff, uint32_t xwidth) {
    if (s_ge_arm_rect < 0) {
        const char *spec = getenv("SR_GE_ARM_RECT");
        s_ge_arm_rect = spec &&
            sscanf(spec, "%d,%d,%d,%d", &s_ge_arm_x0, &s_ge_arm_y0,
                   &s_ge_arm_x1, &s_ge_arm_y1) == 4;
        if (spec && !s_ge_arm_rect) {
            fprintf(stderr, "SR_GE_ARM_RECT: expected x0,y0,x1,y1, got '%s'\n", spec);
        }
    }
    if (!s_ge_arm_rect || xa != s_ge_arm_x0 || ya != s_ge_arm_y0 ||
        xb != s_ge_arm_x1 || yb != s_ge_arm_y1) {
        return;
    }
    int before = g_sr_mem_watch_count;
    sr_add_mem_watch(va0, va0 + stride, "ge_rect_v0");
    sr_add_mem_watch(va1, va1 + stride, "ge_rect_v1");
    if (g_sr_mem_watch_count != before) {
        fprintf(stderr,
                "GE_ARM_RECT frame=%" PRIu32 " rect=(%d,%d)-(%d,%d) va=0x%08" PRIx32 "/0x%08" PRIx32 " stride=%" PRIu32 " watches=%d\n",
                s_ge_frame, xa, ya, xb, yb, va0, va1, stride, g_sr_mem_watch_count);
    }
    uint32_t wa0 = 0, ww0 = 0, wv0 = 0, wp0 = 0;
    uint32_t wa1 = 0, ww1 = 0, wv1 = 0, wp1 = 0;
    int found0 = sr_find_last_writer(va0 + xoff, xwidth, &wa0, &ww0, &wv0, &wp0);
    int found1 = sr_find_last_writer(va1 + xoff, xwidth, &wa1, &ww1, &wv1, &wp1);
    fprintf(stderr,
            "GE_RECT_WRITER frame=%" PRIu32 " xaddr=0x%08" PRIx32 "/0x%08" PRIx32 " writer="
            "%s0x%08" PRIx32 "@0x%08" PRIx32 "/%" PRIu32 "/%08" PRIx32 ",%s0x%08" PRIx32 "@0x%08" PRIx32 "/%" PRIu32 "/%08" PRIx32 "\n",
            s_ge_frame, va0 + xoff, va1 + xoff,
            found0 ? "" : "missing:", wp0, wa0, ww0, wv0,
            found1 ? "" : "missing:", wp1, wa1, ww1, wv1);
}

/* SR_GEMAT=1: dump the T&L state and the first vertex's full pipeline for the first 16
 * transform-mode PRIMs — pinpoints where 3D geometry dies (bad matrix vs bad vertex data). */
static void dump_xform_debug(uint32_t vbase, uint32_t ibase, int idxfmt, const VFmt *vf,
                             int type, int count) {
    static int on = -1, n = 0;
    if (on < 0) on = getenv("SR_GEMAT") ? 1 : 0;
    if (!on || n >= 16) return;
    n++;
    fprintf(stderr, "GEMAT frame=%" PRIu32 " prim type=%d count=%d vtype=0x%06" PRIx32 " vaddr=0x%08" PRIx32 "\n",
            s_ge_frame, type, count, ge.vtype, vbase);
    fprintf(stderr, "  world:"); for (int i=0;i<12;i++) fprintf(stderr, " %.5g", ge.world[i]); fprintf(stderr, "\n");
    fprintf(stderr, "  view :"); for (int i=0;i<12;i++) fprintf(stderr, " %.5g", ge.view[i]);  fprintf(stderr, "\n");
    fprintf(stderr, "  proj :"); for (int i=0;i<16;i++) fprintf(stderr, " %.5g", ge.proj[i]);  fprintf(stderr, "\n");
    fprintf(stderr, "  vp   : xs=%.4g ys=%.4g zs=%.4g xc=%.4g yc=%.4g zc=%.4g offx=%.4g offy=%.4g\n",
            decode_float24(ge.viewport_raw[0]), decode_float24(ge.viewport_raw[1]),
            decode_float24(ge.viewport_raw[2]), decode_float24(ge.viewport_raw[3]),
            decode_float24(ge.viewport_raw[4]), decode_float24(ge.viewport_raw[5]),
            (float)(ge.offsetx & 0xFFFF) / 16.0f, (float)(ge.offsety & 0xFFFF) / 16.0f);
    uint32_t a = prim_vtx_addr(vbase, ibase, idxfmt, 0, vf->stride);
    float mx,my,mz, wx,wy,wz, cx,cy,cz, X,Y,Z,W;
    read_pos(a, vf, &mx, &my, &mz);
    mat43_mul(ge.world, mx, my, mz, &wx, &wy, &wz);
    mat43_mul(ge.view,  wx, wy, wz, &cx, &cy, &cz);
    mat44_mul(ge.proj,  cx, cy, cz, &X, &Y, &Z, &W);
    fprintf(stderr, "  v0: model=(%.4g,%.4g,%.4g) world=(%.4g,%.4g,%.4g) view=(%.4g,%.4g,%.4g) clip=(%.4g,%.4g,%.4g) clipw=%.4g%s\n",
            mx,my,mz, wx,wy,wz, cx,cy,cz, X,Y,Z, W, W <= 0.0f ? "  << NEAR-REJECTED" : "");
}

/* Fast clear-mode rectangle fill: when both colour and alpha are written the packed value is
 * constant across the rect, so rows are written directly (no per-pixel state checks). */
static void fill_rect_clear_fast(int xa, int ya, int xb, int yb, int r, int g, int b, int a) {
    int cx1 = ge.scis_x1 > 0 ? ge.scis_x1 : 0,   cy1 = ge.scis_y1 > 0 ? ge.scis_y1 : 0;
    const int last_col = raster_columns() - 1;
    int cx2 = (int)ge.scis_x2 < last_col ? (int)ge.scis_x2 : last_col;
    int cy2 = ge.scis_y2 < 271 ? ge.scis_y2 : 271;
    if (s_wing) { cx1 = s_wing_x0; cx2 = s_wing_x1; }
    if (xa < cx1) xa = cx1;
    if (xb > cx2 + 1) xb = cx2 + 1;
    if (ya < cy1) ya = cy1;
    if (yb > cy2 + 1) yb = cy2 + 1;
    if (xa >= xb || ya >= yb) return;
    if (s_wing) {
        uint32_t cw = pack_fb(r, g, b, a);
        for (int y = ya; y < yb; y++)
            for (int x = xa; x < xb; x++) s_wing->color[WING_PX(x, y)] = cw;
        return;
    }
    if (s_stat_on > 0 && xa <= 240 && 240 < xb && ya <= 136 && 136 < yb && s_pxc < 32) {
        s_pxc++;
        fprintf(stderr, "PXC f=%" PRIu32 " CLEARFILL rect=(%d,%d)-(%d,%d) rgba=(%d,%d,%d,%d) fbp=0x%08" PRIx32 "\n",
                s_ge_frame, xa, ya, xb, yb, r, g, b, a, ge.fbp);
    }
    uint32_t c = pack_fb(r, g, b, a);
    uint32_t stride = ge.fbw ? ge.fbw : 512;
    uint32_t fb = ge_fb_addr();
    int wide = (ge.fbfmt & 3) == 3;
    const uint32_t bytes = wide ? 4u : 2u;
    for (int y = ya; y < yb; y++) {
        uint32_t row = fb + (uint32_t)y * stride * bytes;
        int end = xb;
        if (ge_fb_past_vram(row + (uint32_t)(xb - 1) * bytes, bytes)) {
            const uint32_t limit = SR_VRAM_CPU_BASE + 0x00200000u;
            if (row >= limit) break;
            end = (int)((limit - row) / bytes);
            if (end <= xa) break;
        }
        if (wide) for (int x = xa; x < end; x++) MEM_W32(row + (uint32_t)x*4, c);
        else      for (int x = xa; x < end; x++) MEM_W16(row + (uint32_t)x*2, (uint16_t)c);
        g_ge_pixels += (unsigned long)(end - xa);
    }
}

/* A clear-mode sprite that writes colour but not alpha, undithered and unmasked, on an 8888
 * target: each pixel takes the sprite's RGB and keeps its own alpha (compose_px_rgba's clear
 * branch), so its rows are written in place here instead of composing pixel by pixel. It
 * writes the same bytes and adds the same counts as put_px_rgba over the rectangle, and runs
 * only when nothing else would see the difference: no wing pass (whose pixels go to its
 * canvas), SR_GESTAT statistics or host twin (which each pixel also updates), both corners
 * inside the drawable area (pixel_in_bounds is a rectangle), and the whole span from the
 * first pixel to the last, padding included, eligible for in-place access
 * (ge_fb_direct_span), where each pixel's own load and store would be in place too. Otherwise
 * it returns 0 and the caller composes each pixel. */
static int fill_rect_clear_rgb8888(int xa, int ya, int xb, int yb, const Vtx *color) {
#ifdef SR_GE_VRAM_DECODER_CLI
    (void)xa; (void)ya; (void)xb; (void)yb; (void)color;
    return 0;
#else
    const uint32_t stride = ge.fbw ? ge.fbw : 512u;
    if (s_wing || s_stat_on > 0 || s_twin_mode != 0 || (ge.fbfmt & 3u) != 3u ||
        xa >= xb || ya >= yb || !pixel_in_bounds(xa, ya) || !pixel_in_bounds(xb - 1, yb - 1))
        return 0;

    /* Pixel (x, y) is at SR_PHYS(fb + 4 * (y * stride + x)), the sum write_fb_raw forms. The
     * 29-bit mask commutes with the addition, and the span is below 4 * (272 * 0xFFFF + 512)
     * bytes, far below 2^29, so once ge_fb_direct_span has put [first, end) inside VRAM each
     * pixel lies at first + 4 * ((y - ya) * stride + x - xa); a span that wrapped would have an
     * end below its first and fail that check. Overlapping rows set the same RGB and
     * preserve the same alpha. */
    const uint32_t fb = ge_fb_addr();
    const uint32_t first = SR_PHYS(fb + 4u * ((uint32_t)ya * stride + (uint32_t)xa));
    const uint32_t end = SR_PHYS(fb + 4u * ((uint32_t)(yb - 1) * stride + (uint32_t)xb));
    if (!ge_fb_direct_span(first, end - first)) return 0;

    const uint32_t rgb = pack8888(clamp8(color->r), clamp8(color->g), clamp8(color->b), 0);
    uint8_t *row = SR_HOST_LINEAR(first);
    const unsigned columns = (unsigned)(xb - xa);
    for (int y = ya; y < yb; ++y) {
        for (unsigned x = 0; x < columns; ++x) {
            uint8_t *pixel = row + 4u * x;
            uint32_t old;
            memcpy(&old, pixel, sizeof old);
            const uint32_t value = rgb | (old & 0xFF000000u);
            memcpy(pixel, &value, sizeof value);
        }
        if (y + 1 < yb) row += 4u * stride;
    }

    /* compose_px_rgba's counts: one load and one store per pixel, each through ge_fb_host. */
    const unsigned long pixels = (unsigned long)columns * (unsigned long)(yb - ya);
    extern unsigned long g_list_writes, g_list_nonblack, g_list_clearpx;
    s_fb_direct_accesses += 2ull * pixels;
    g_ge_pixels += pixels;
    if (s_in3d) s_stat.px3d += pixels; else s_stat.px2d += pixels;
    g_list_writes += pixels;
    if (rgb) g_list_nonblack += pixels;
    g_list_clearpx += pixels;
    return 1;
#endif
}

/* A colour clear repeats the dither matrix every four pixels. Keep the
 * masked bits of each destination, including stencil on RGB-only clears. */
static int clear_tile(int x, int y, int w, int h, const Vtx *c) {
    const unsigned bpp = (ge.fbfmt & 3) == 3 ? 4 : 2;
    uint8_t *dst = direct_rect(x, y, w, h, bpp);
    if (!dst) return 0;
    uint32_t mask = fb_write_mask_native(), tile[4][4];
    if (!(ge.clear_mode & 0x200)) mask |= pack_fb(0, 0, 0, 255);
    unsigned lit[4][4];
    for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
        int d = ge.dither_enable ? ge.dith[(y + j) & 3][(x + i) & 3] : 0;
        int r = clamp8(c->r + d), g = clamp8(c->g + d), b = clamp8(c->b + d);
        tile[j][i] = pack_fb(r, g, b, clamp8(c->a)) & ~mask;
        lit[j][i] = (r | g | b) != 0;
    }
    unsigned nonblack = 0;
    for (int j = 0; j < h; j++) {
        uint8_t *row = dst + j * (ge.fbw ? ge.fbw : 512u) * bpp;
        for (int i = 0; i < w; i++) {
            uint8_t *p = row + i * bpp;
            uint32_t value = tile[j & 3][i & 3];
            if (bpp == 4) {
                uint32_t old;
                memcpy(&old, p, 4);
                value |= old & mask;
                memcpy(p, &value, 4);
            } else {
                uint16_t old;
                memcpy(&old, p, 2);
                old = (uint16_t)(value | (old & mask));
                memcpy(p, &old, 2);
            }
            nonblack += lit[j & 3][i & 3];
        }
    }
    unsigned pixels = w * h;
    s_fb_direct_accesses += 2ull * pixels;
    g_ge_pixels += pixels;
    if (s_in3d) s_stat.px3d += pixels; else s_stat.px2d += pixels;
    g_list_writes += pixels;
    g_list_nonblack += nonblack;
    g_list_clearpx += pixels;
    s_2d_paths |= 4;
    return 1;
}

/* Rasterise a sprite (axis-aligned rect from two corner vertices). Used by both modes;
 * persp=1 recovers UV from the over-w storage and depth-tests with the second vertex's z.
 * During a wing pass (s_wing) it draws into that canvas, host-only, like raster_tri. */
static int s_sprite_subpixel_noted;   /* fill_sprite's once-per-run note */

/* The texel under pixel p's centre, in whole numbers up to the end: a tie is a whole quotient, and one
 * less over the bar is the texel below it. */
static float sprite_sample(GeSpriteStep step, double start, double dir, int p) {
    if (!step.span) return (float)(start + p * dir);
    return (float)ge_line_floordiv(step.first + (int64_t)p * step.delta, step.span) * (step.unit / 16.0f);
}

static void fill_sprite(const Vtx *p0, const Vtx *p1, int persp) {
    if (vtx_nonfinite(p0, p1, NULL)) return;
    const int wing = s_wing != NULL;
    if (s_ge_timing_model && !wing) ge_time_sprite(p0, p1, persp);
    if (__builtin_expect(s_texcache_on, 0) && !wing) texcache_draw((const Vtx *const[]){ p0, p1 }, 2, persp);
    if (!wing && (ge.ztest_enable || (ge.clear && (ge.clear_mode & 0x400u))) &&
        !ge_zbuf_prepare_current()) return;
    /* Once per run, the first through-mode sprite whose corners lie off the pixel grid names the
     * rule both renderers apply to it (ge_sprite_axis). */
    if (!persp && !wing && !s_sprite_subpixel_noted &&
        (p0->x != floorf(p0->x) || p1->x != floorf(p1->x) ||
         p0->y != floorf(p0->y) || p1->y != floorf(p1->y))) {
        s_sprite_subpixel_noted = 1;
        fprintf(stderr, "GE: through-mode sprite with sub-pixel corners: pixel centres inside its "
                "28.4 corners are covered and sampled there (which pixels: PSP-measured, #5832; "
                "texels measured for quarter offsets in #6244)\n");
    }
    if (s_gpu && s_gpu->sprite && !wing) {
        uint64_t profile_started = ge_cpu_profile_begin();
        int handled = s_gpu->sprite(p0, p1, persp);
        ge_cpu_profile_end(GE_CPU_GPU_HOOK, profile_started);
        /* gpuprim, not the counters below: a taken primitive returns before them. */
        if (handled) { s_stat.gpuprim++; return; }
    }

    const GeSprite s = ge_sprite_prepare(p0, p1, persp);
    const int turned = s.turned, xa = s.x.first, xb = s.x.end, ya = s.y.first, yb = s.y.end;

    if (ge.clear) {
        const int moved = ge.region_start != 0u;   /* each pixel moves (region_move) */
        /* Clear-mode: bit 10 clears depth (to the sprite's z), bits 8/9 colour/alpha. */
        if ((ge.clear_mode & 0x400) && !moved)
            zbuf_fill_rect(xa, ya, xb - 1, yb - 1, (uint16_t)p1->z);
        who_init();
        if (s_who_x >= 0 && s_who_x >= xa && s_who_x < xb && s_who_y >= ya && s_who_y < yb && s_pixwho_n < 400) {
            s_pixwho_n++;
            fprintf(stderr, "PIXWHO f=%" PRIu32 " CLEARSPR mode=0x%03" PRIx32 " z=%.0f rect=(%d,%d)-(%d,%d) rgba=(%d,%d,%d,%d)\n",
                    s_ge_frame, ge.clear_mode, p1->z, xa, ya, xb, yb, p1->r, p1->g, p1->b, p1->a);
        }
        int wc = (ge.clear_mode & 0x100) != 0, wa = (ge.clear_mode & 0x200) != 0;
        if (!wc && !wa && !moved) return;
        /* Clear mode still dithers and still honours the pixel masks (PSP-GE-RASTER-001
         * clr-ca-dth565, clr-ca-dth8888, clr-ca-msk); only an unmasked, undithered full
         * clear writes one constant value. */
        if (!moved && wc && wa && !ge.dither_enable && fb_write_mask_native() == 0u) {
            fill_rect_clear_fast(xa, ya, xb, yb, p1->r, p1->g, p1->b, p1->a);
            return;
        }
        if (!moved && wc && !wa && !ge.dither_enable && fb_write_mask_native() == 0u &&
            fill_rect_clear_rgb8888(xa, ya, xb, yb, p1))
            return;
        int cx0, cy0, cx1, cy1;
        pixel_bounds_rect(&cx0, &cy0, &cx1, &cy1);
        int cxa = xa > cx0 ? xa : cx0, cxb = xb < cx1 + 1 ? xb : cx1 + 1;
        int cya = ya > cy0 ? ya : cy0, cyb = yb < cy1 + 1 ? yb : cy1 + 1;
        if (cxa >= cxb || cya >= cyb) return;
        if (wc && s_raster_mutant != GE_RASTER_MUTANT_DITHER_SHIFTED &&
            clear_tile(cxa, cya, cxb - cxa, cyb - cya, p1)) return;
        for (int y=cya; y<cyb; y++) for (int x=cxa; x<cxb; x++) {
            if (moved) clear_px(x, y, p1->z, p1->r, p1->g, p1->b, p1->a);
            else put_px_rgba(x, y, p1->r, p1->g, p1->b, p1->a);
        }
        return;
    }

    if (!zrange_ok(p1->z, persp)) { if (s_stat_on > 0) s_stat.zrange++; return; }
    uint16_t pz = clamp_z(p1->z);
    int use_z = persp ? ge.ztest_enable : thru_ztest();
    int fog = (persp && ge.fog_enable) ? (int)(clampf01(p1->fog)*256.0f) : 256;
    s_in3d = persp;
    if (persp) s_stat.spr3d++; else s_stat.spr2d++;
    /* The texture coordinate is linear across the rectangle and each pixel samples it at
     * its centre (PSP-GE-SAMPLE-001, the rule sample_level_f documents): u runs from the
     * u of the vertex on the left edge to the u of the vertex on the right edge, whichever
     * endpoint each is, and likewise v (ge_sprite_span, above). */
    /* Round once at the sample. Rounding the start and step to float separately puts 20 - 19.5 * 20/30
     * just below 7 and drops a sixteenth of the filter weight (#6099). The PSP weights here are unmeasured. */
    const double u_dir = ge_sprite_slope(s.x, persp);
    const double v_dir = ge_sprite_slope(s.y, persp);
    GeSpriteStep step[2];
    const int stepped = ge_sprite_steps(&ge, &s, persp, step);
    const GeSpriteStep us = stepped ? step[0] : (GeSpriteStep){0};
    const GeSpriteStep vs = stepped ? step[1] : (GeSpriteStep){0};
    const double u_start = ge_sprite_start(s.x, persp, u_dir);
    const double v_start = ge_sprite_start(s.y, persp, v_dir);
    float rho2 = tex_footprint_rho2((float)u_dir, 0.0f, 0.0f, (float)v_dir);
    int spr_auto16 = ge_tex_mip_active(&ge) ? ge_lod_log16(sqrtf(rho2)) : 0;
    /* The slope mode's 1/w: 1 in through mode; a transform-mode sprite takes its second
     * vertex's, as it does for colour, depth and fog (unmeasured on a PSP). */
    float sq = persp ? p1->rw : 1.0f;

    /* SR_PIXWHO probe: the sprite path owned only its clear-mode case, so a misrendered
     * row owned by a textured sprite had no way to name the draw. Name the full sampling
     * state here -- rectangle, the texel coordinate the probe pixel actually reads, the
     * texture window, and the filter/wrap bits that decide what happens outside it. */
    who_init();
    if (s_who_x >= 0 && s_who_x >= xa && s_who_x < xb && s_who_y >= ya && s_who_y < yb && s_pixwho_n < 400) {
        s_pixwho_n++;
        const float who_u = sprite_sample(us, u_start, u_dir, s_who_x - xa);
        const float who_v = sprite_sample(vs, v_start, v_dir, s_who_y - ya);
        fprintf(stderr,
                "PIXWHO f=%" PRIu32 " SPRITE persp=%d rect=(%d,%d)-(%d,%d) uv=(%.2f,%.2f) "
                "tex=0x%08" PRIx32 " fmt=%" PRIu32 " size=%dx%d bufw=%" PRIu32 " filter=0x%08" PRIx32 " wrap=0x%08" PRIx32 " "
                "rgba=(%d,%d,%d,%d) scissor=%d,%d-%d,%d\n",
                s_ge_frame, persp, xa, ya, xb, yb,
                turned ? who_v : who_u, turned ? who_u : who_v,
                ge.tex_addr, ge.tex_fmt & 0xFu, ge.tex_w, ge.tex_h, ge.tex_bufw,
                ge.tex_filter, ge.tex_wrap, p1->r, p1->g, p1->b, p1->a,
                ge.scis_x1, ge.scis_y1, ge.scis_x2, ge.scis_y2);
    }

    /* Only the pixels put_px_rgba_tested would accept are shaded: the sprite's rectangle clipped to
     * the scissor and the target (pixel_bounds_rect), as a triangle's bounding box already is. Each
     * pixel's texture coordinate is still taken from the sprite's own corner, so the pixels
     * written are the same (#3407, path 5). With SR_GESTAT on, the counters shade() keeps (alpha
     * test failures, fog, texture alpha) count only those pixels, as for a triangle. */
    int cx0, cy0, cx1, cy1;
    pixel_bounds_rect(&cx0, &cy0, &cx1, &cy1);
    int cxa = xa > cx0 ? xa : cx0, cxb = xb < cx1 + 1 ? xb : cx1 + 1;
    int cya = ya > cy0 ? ya : cy0, cyb = yb < cy1 + 1 ? yb : cy1 + 1;
    if (cxa >= cxb || cya >= cyb) return;
    uint8_t *dst = direct_rgba(cxa, cya, cxb - cxa, cyb - cya, use_z);
    /* Movie strips replace RGBA. Use the same coordinates and tap weights
     * even for a fractional origin or a clipped first column. */
    int strip = dst && !persp && !turned && ge.tex_fmt == 3 && ge.tex_func == 0x103 &&
                !ge.atest_enable && !ge.color_test_enable && !p1->highlight &&
                (xb - xa == 32 || xb - xa == 64) && u_dir == 1 && v_dir == 1;
    draw_texture_begin((cxb - cxa) * (cyb - cya), strip);
    strip = strip && s_draw_tex.bytes;
    for (int y = cya; y < cyb; y++) {
        float fv = sprite_sample(vs, v_start, v_dir, y - ya);
        s_sprite_shaded_px += (uint64_t)(cxb - cxa);
        for (int x = cxa; x < cxb; x++) {
            float u = sprite_sample(us, u_start, u_dir, x - xa);
            int r, g, b, a;
            if (strip) sample_tex_f(u, fv, 0, 0, 0, &r, &g, &b, &a);
            else if (!shade(turned ? fv : u, turned ? u : fv, rho2, spr_auto16, sq, fog, p1->r, p1->g, p1->b, p1->a, p1->highlight, &r, &g, &b, &a)) continue;
            if (dst) direct_pixel(dst + 4u * ((y - cya) * (ge.fbw ? ge.fbw : 512u) + x - cxa), r,g,b,a);
            else put_px_rgba_tested(x, y, pz, use_z, r, g, b, a);
        }
    }
    s_draw_tex.bytes = NULL;
}

static void wide_sprite(const Vtx *p0, const Vtx *p1, int persp);

static void fill_sprite_and_wings(const Vtx *p0, const Vtx *p1, int persp) {
    if (__builtin_expect(s_wide_d != 0, 0)) {
        wide_fresh();
        fill_sprite(p0, p1, persp);
        if (s_motion_tap) s_motion_tap->rastered(s_motion_tap->user, p0, p1, NULL);   /* as raster_tri_and_wings */
        wide_sprite(p0, p1, persp);
        return;
    }
    fill_sprite(p0, p1, persp);
    if (s_motion_tap) s_motion_tap->rastered(s_motion_tap->user, p0, p1, NULL);
}

/* ---- widescreen Fill: which primitives reach a wing canvas ------------------------------- */

static uint32_t ge_wide_norm(uint32_t addr) { return ge_target_addr(addr); }

static GeWideSlot *wide_slot_for(uint32_t fb) {
    for (int i = 0; i < GE_WIDE_SLOTS; i++)
        if (s_wide_slot[i].fb && s_wide_slot[i].fb == fb) return &s_wide_slot[i];
    return NULL;
}

/* The canvas the current draw may reach: Fill is on, the target is a display framebuffer,
 * and the guest scissor spans the screen's width. A narrower scissor is a viewport or a UI
 * clip, and what lies outside it is not the scene's. A region start moves the picture, but not
 * the canvas. */
static GeWideSlot *wide_target(void) {
    if (ge.scis_x1 > 0 || ge.scis_x2 < 479 || ge.region_start) return NULL;
    return wide_slot_for(ge_fb_addr());
}

static void wide_clear_slot(GeWideSlot *w) {
    s_wide_run.count = 0;   /* a run never crosses into a new frame or wing width */
    w->drawn = 0;
    w->stale = 0;
    w->epoch = ++s_wide_epochs ? s_wide_epochs : ++s_wide_epochs;   /* never 0 */
    if (w->color) memset(w->color, 0, (size_t)GE_WIDE_CANVAS_W * 272u * sizeof *w->color);
    if (w->depth) memset(w->depth, 0, (size_t)GE_WIDE_CANVAS_W * 272u * sizeof *w->depth);
}

/* A triangle or sprite is about to be drawn into the current framebuffer. If that buffer was
 * shown since its canvas was last cleared, a new frame has begun there: clear the canvas, so
 * its wings never hold the shown frame's pixels. A frame presented again with no draw in
 * between keeps its wings. Any scissor counts: a frame whose draws all reach no wing still
 * starts here, and its wings are then black. */
static void wide_fresh(void) {
    GeWideSlot *w = wide_slot_for(ge_fb_addr());
    if (w && w->stale) wide_clear_slot(w);
}

static void wide_free_slot(GeWideSlot *w) {
    free(w->color);
    free(w->depth);
    memset(w, 0, sizeof *w);
}

static int wide_sw_canvas(GeWideSlot *w) {
    if (w->color && w->depth) return 1;
    w->color = (uint32_t *)calloc((size_t)GE_WIDE_CANVAS_W * 272u, sizeof *w->color);
    w->depth = (uint16_t *)calloc((size_t)GE_WIDE_CANVAS_W * 272u, sizeof *w->depth);
    if (w->color && w->depth) return 1;
    static int reported = 0;
    if (!reported) {
        reported = 1;
        fprintf(stderr, "GE_WIDE: no memory for a wing canvas; Fill draws no wings\n");
    }
    free(w->color); free(w->depth);
    w->color = NULL; w->depth = NULL;
    return 0;
}

/* One primitive into canvas columns [x0, x1] of w, its vertices already moved there. A GPU
 * backend draws its own canvases; without one the software rasterizer draws this one. The
 * canvas was already cleared if this frame is new (wide_fresh), and `drawn` is set only by a
 * primitive that was really drawn: a backend's wing hook returns 0 for one it dropped. A
 * software wing pass is host-only, so the frame statistics and the SR_PIXWHO probe keep
 * counting the guest's draws alone. */
static void wide_pass(GeWideSlot *w, int x0, int x1, const Vtx *v, int sprite, int persp) {
    if (s_gpu) {
        int drew = 0;
        if (sprite) { if (s_gpu->wing_sprite) drew = s_gpu->wing_sprite(w->fb, x0, x1, &v[0], &v[1], persp); }
        else if (s_gpu->wing_tri) drew = s_gpu->wing_tri(w->fb, x0, x1, &v[0], &v[1], &v[2], persp);
        if (drew) w->drawn = 1;
        return;
    }
    if (!wide_sw_canvas(w)) return;
    w->fmt = (int)(ge.fbfmt & 3);
    who_init();
    const int who_x = s_who_x;
    __typeof__(s_stat) stat = s_stat;
    s_who_x = -1;
    s_wing = w; s_wing_x0 = x0; s_wing_x1 = x1;
    if (sprite) fill_sprite(&v[0], &v[1], persp);
    else        raster_tri(&v[0], &v[1], &v[2], persp);
    s_wing = NULL;
    s_who_x = who_x;
    s_stat = stat;
    w->drawn = 1;
}

/* A transform-mode triangle that leaves the screen is drawn again in each wing it reaches.
 * Its positions are first snapped to the 28.4 grid raster_tri snaps to, so the whole-
 * pixel shift is exact and the canvas rasterizes the triangle the guest's draw would give on
 * a wider screen. Through-mode triangles stay in the centre. */
static void wide_tri(const Vtx *A, const Vtx *B, const Vtx *C, int persp) {
    if (!persp || s_wing || vtx_nonfinite(A, B, C)) return;
    GeWideSlot *w = wide_target();
    if (!w) return;
    const int d = s_wide_d;
    Vtx snap[3] = { *A, *B, *C }, v[3];
    float lo = 0.0f, hi = 0.0f;
    for (int i = 0; i < 3; i++) {
        snap[i].x = ge_corner_snap(snap[i].x, snap[i].rw);
        if (i == 0 || snap[i].x < lo) lo = snap[i].x;
        if (i == 0 || snap[i].x > hi) hi = snap[i].x;
    }
    if (lo < 0.0f) {
        for (int i = 0; i < 3; i++) { v[i] = snap[i]; v[i].x += (float)d; }
        wide_pass(w, 0, d - 1, v, 0, persp);
    }
    if (hi > 480.0f) {
        for (int i = 0; i < 3; i++) { v[i] = snap[i]; v[i].x += (float)(d - 480); }
        wide_pass(w, d, 2 * d - 1, v, 0, persp);
    }
}

/* A through-mode sprite stretched across one wing: `right` 0 for the left one. */
static void wide_stretch(GeWideSlot *w, const Vtx *p0, const Vtx *p1, int right) {
    const int d = s_wide_d, x = right ? d : 0;
    const int l = p0->x <= p1->x ? 0 : 1;   /* the vertex on the left edge stays there */
    Vtx v[2] = { *p0, *p1 };
    v[l].x = (float)x;
    v[1 - l].x = (float)(x + d);
    wide_pass(w, x, x + d - 1, v, 1, 0);
}

/* Fill treats a texture up to one 64-pixel strip on each axis as small. Exclude views into
 * either display buffer, even at an offset. Bound both images as 8888, with whole 4x8 tiles
 * for the texture. A second level or a VRAM wrap would need its own overlap check. */
static int wide_fade_texture(void) {
    if (!ge.tex_addr || ge.tex_w < 1 || ge.tex_h < 1 || ge.tex_w > 64 || ge.tex_h > 64 ||
        ge.tex_fmt > 10 || ge_tex_mip_active(&ge)) return 0;
    const uint32_t pitch = ge.tex_bufw > (uint32_t)ge.tex_w ? ge.tex_bufw : (uint32_t)ge.tex_w;
    const uint32_t bytes = ((pitch + 3u) & ~3u) * 4u * ((ge.tex_h + 7u) & ~7u);
    const uint32_t tex = ge_wide_norm(ge.tex_addr);
    if (!sr_inrange_n(ge.tex_addr, bytes) || (ge_is_vram_view(ge.tex_addr) &&
        ((ge.tex_addr & 0x00200000u) || tex + bytes > 0x04200000u)))
        return 0;
    const uint32_t stride = ge.fbw > 512u ? ge.fbw : 512u;
    for (int i = 0; i < GE_WIDE_SLOTS; i++) {
        const uint32_t fb = s_wide_slot[i].fb;
        if (fb && tex < fb + stride * 272u * 4u && fb < tex + bytes) return 0;
    }
    return 1;
}

static void wide_strip_state(GeWideStripState *k, const Vtx *p0, const Vtx *p1) {
    memset(k, 0, sizeof *k);   /* unused fields and padding are 0: wide_strip compares with memcmp */
    k->top = ge_corner_snap(fminf(p0->y, p1->y), 1.0f);
    k->bottom = ge_corner_snap(fmaxf(p0->y, p1->y), 1.0f);
    k->r = p1->r; k->g = p1->g; k->b = p1->b; k->a = p1->a; k->z = p1->z;
    k->fb = ge_fb_addr();
    k->fbw = ge.fbw; k->fbfmt = ge.fbfmt; k->zbp = ge.zbp; k->zbw = ge.zbw;
    k->clear = ge.clear != 0;
    k->mask_rgb = ge.mask_rgb;
    k->mask_alpha = ge.mask_alpha;
    k->dither = ge.dither_enable;
    if (k->dither) memcpy(k->dith, ge.dith, sizeof k->dith);
    if (k->clear) { k->clear_mode = ge.clear_mode; return; }   /* it ignores the rest */
    if (ge.tex_enable) {
        k->tex_addr = ge.tex_addr; k->tex_bufw = ge.tex_bufw; k->tex_fmt = ge.tex_fmt;
        k->tex_w = ge.tex_w; k->tex_h = ge.tex_h; k->tex_swizzle = ge.tex_swizzle;
        k->tex_wrap = ge.tex_wrap; k->tex_filter = ge.tex_filter;
        k->tex_func = ge.tex_func; k->tex_env = ge.tex_env;
        if (ge.tex_fmt >= 4 && ge.tex_fmt <= 7) {
            k->clut_fmt = ge.clut_fmt; k->clut_gen = ge.clut_gen;
        }
    }
    k->minz = ge.minz;
    k->maxz = ge.maxz;
    k->zwrite_disable = ge.zwrite_disable;
    if ((k->blend = ge.blend_enable) != 0) {
        k->blend_mode = ge.blend_mode; k->blend_fixa = ge.blend_fixa; k->blend_fixb = ge.blend_fixb;
    }
    if ((k->atest = ge.atest_enable) != 0) k->atest_word = ge.atest;
    if ((k->stencil = ge.stencil_enable) != 0) {
        k->stencil_test = ge.stencil_test; k->stencil_op = ge.stencil_op;
    }
    if ((k->ztest_on = ge.ztest_enable) != 0) k->ztest = ge.ztest;
    if ((k->ctest = ge.color_test_enable) != 0) {
        k->ctest_word = ge.color_test; k->ctest_ref = ge.color_ref; k->ctest_mask = ge.color_test_mask;
    }
    if ((k->logic = ge.logic_op_enable) != 0) k->logic_op = ge.logic_op;
}

/* One strip of a whole-screen effect (#5870): some games draw a fade in strips of 64 pixels, each
 * with its own clip area, because that is faster on a PSP. Through-mode strips count as one effect
 * when each covers the screen's full height, all are drawn into the same target with the same
 * state and colour, each begins where the run ends on one side, and no other draw comes between
 * them. Once they cover the screen, each wing gets the effect once, from the strip next to it.
 *
 * Why the wings wait for the last strip: drawing the edge strip into its wing at once would need no
 * memory of earlier draws, but the first strip of a fade and a full-height panel at the edge are the
 * same draw. Only the strips that follow tell them apart. What has to be kept is one run: its columns,
 * its state and the strips at its two ends, never the strips between them.
 *
 * [x0, x1) are the columns the sprite covers, before the scissor. */
static void wide_strip(GeWideSlot *w, const Vtx *p0, const Vtx *p1, int x0, int x1) {
    if (x0 < (int)ge.scis_x1) x0 = (int)ge.scis_x1;
    if (x1 > (int)ge.scis_x2 + 1) x1 = (int)ge.scis_x2 + 1;
    if (x0 < 0) x0 = 0;
    if (x1 > 480) x1 = 480;
    if (x0 >= x1) { s_wide_run.count = 0; return; }
    GeWideStripState state;
    wide_strip_state(&state, p0, p1);
    const int same = s_wide_run.count && memcmp(&state, &s_wide_run.state, sizeof state) == 0;
    if (same && x0 == s_wide_run.x1) {
        s_wide_run.x1 = x1;
        s_wide_run.right[0] = *p0; s_wide_run.right[1] = *p1;
    } else if (same && x1 == s_wide_run.x0) {
        s_wide_run.x0 = x0;
        s_wide_run.left[0] = *p0; s_wide_run.left[1] = *p1;
    } else {
        s_wide_run.count = 0;
        s_wide_run.x0 = x0;
        s_wide_run.x1 = x1;
        memcpy(&s_wide_run.state, &state, sizeof state);
        s_wide_run.left[0] = s_wide_run.right[0] = *p0;
        s_wide_run.left[1] = s_wide_run.right[1] = *p1;
    }
    s_wide_run.count++;
    if (s_wide_run.x0 > 0 || s_wide_run.x1 < 480) return;
    const int split = s_wide_run.count == 2 && (x0 == 240 || x1 == 240);
    s_wide_run.count = 0;
    if (split) return;   /* two equal halves could be two players */
    wide_stretch(w, &s_wide_run.left[0], &s_wide_run.left[1], 0);
    wide_stretch(w, &s_wide_run.right[0], &s_wide_run.right[1], 1);
}

/* Sprites: a transform-mode sprite that leaves the screen is shifted like a triangle. Two
 * through-mode kinds are stretched across a wing instead, because without them the wings go
 * stale or stay bright through a fade: a clear-mode sprite that reaches that screen edge
 * (sceGuClear's 64-pixel strips reach both), and a flat or small-texture fade over the whole
 * screen. Blurs and glows that sample the picture stay in the centre.
 * Which columns and rows a sprite covers is ge_sprite_span's answer, as in the centre. */
static void wide_sprite(const Vtx *p0, const Vtx *p1, int persp) {
    if (s_wing) return;
    if (vtx_nonfinite(p0, p1, NULL)) { s_wide_run.count = 0; return; }
    int xa, xb, ya, yb;
    float c[2];
    ge_sprite_span(p0->x, p0->rw, p1->x, p1->rw, persp, 1, 0.0f, 0.0f, &xa, &xb, &c[0], &c[1]);
    ge_sprite_span(p0->y, p0->rw, p1->y, p1->rw, persp, 0, 0.0f, 0.0f, &ya, &yb, &c[0], &c[1]);
    GeWideSlot *w = wide_target();
    if (persp) {
        s_wide_run.count = 0;
        if (!w) return;
        /* Snapped to the 28.4 grid first, as in wide_tri: the whole-pixel shift is then exact, so
         * the canvas covers and samples the columns a wider screen would. */
        const int d = s_wide_d;
        const float x0 = ge_corner_snap(p0->x, p0->rw), x1 = ge_corner_snap(p1->x, p1->rw);
        Vtx v[2] = { *p0, *p1 };
        if (xa < 0) {
            v[0].x = x0 + (float)d; v[1].x = x1 + (float)d;
            wide_pass(w, 0, d - 1, v, 1, persp);
        }
        if (xb > 480) {
            v[0].x = x0 + (float)(d - 480); v[1].x = x1 + (float)(d - 480);
            wide_pass(w, d, 2 * d - 1, v, 1, persp);
        }
        return;
    }
    const int full_height = ya <= 0 && yb >= 272 && ge.scis_y1 <= 0 && ge.scis_y2 >= 271;
    const int fade = full_height && raster_columns() >= 480 && (!ge.tex_enable || wide_fade_texture());
    if (w && (ge.clear || (fade && xa <= 0 && xb >= 480))) {
        s_wide_run.count = 0;
        if (xa <= 0) wide_stretch(w, p0, p1, 0);
        if (xb >= 480) wide_stretch(w, p0, p1, 1);
        return;
    }
    w = wide_slot_for(ge_fb_addr());
    if (w && (fade || (ge.clear && full_height)))
        wide_strip(w, p0, p1, xa, xb);
    else
        s_wide_run.count = 0;
}

int ge_wide_wing_for(int window_w, int window_h) {
    if (window_w <= 0 || window_h <= 0) return 0;
    const long long canvas = 272LL * window_w / window_h;   /* the window's width at 272 rows */
    long long d = (canvas - 480) / 2;
    if (d <= 0) return 0;
    d &= ~3LL;
    return d > GE_WIDE_MAX_WING ? GE_WIDE_MAX_WING : (int)d;
}

int ge_wide_wing_for_shape(int shape, int window_w, int window_h) {
    switch (shape) {
        case ACE_WIDE_SHAPE_16_9: return ge_wide_wing_for(16, 9);
        case ACE_WIDE_SHAPE_21_9: return ge_wide_wing_for(21, 9);
        case ACE_WIDE_SHAPE_32_9: return ge_wide_wing_for(32, 9);
        default: return ge_wide_wing_for(window_w, window_h);
    }
}

int ge_wide_set_wing(int wing) {
    if (wing < 0) wing = 0;
    if (wing > GE_WIDE_MAX_WING) wing = GE_WIDE_MAX_WING;
    wing &= ~3;
    if (wing == s_wide_d) return wing;
    s_wide_d = wing;
    for (int i = 0; i < GE_WIDE_SLOTS; i++) {
        if (!wing) wide_free_slot(&s_wide_slot[i]);
        else wide_clear_slot(&s_wide_slot[i]);   /* the old columns are at the old width */
    }
    return wing;
}

int ge_wide_wing(void) { return s_wide_d; }

/* The Ace cull key (contract 11.3.6): the hook scales only while the run asked for it (gui.c
 * sets this from the effective SR_ACE line) and Widescreen has a wing. */
static int s_cull_on;
static unsigned long s_cull_calls;
static unsigned long s_cull_untracked;
void ge_wide_set_cull(int on) { s_cull_on = on ? 1 : 0; }
unsigned long ge_wide_cull_calls(void) { return s_cull_calls; }
unsigned long ge_wide_cull_untracked(void) { return s_cull_untracked; }

/* A matrix the hook scaled is remembered with the four x-row words it left, so a call that finds
 * those words unchanged (the title did not rebuild the matrix since) does not scale it again. The
 * table is open-addressed by the matrix's full address, so two matrices cannot share an entry.
 *
 * An entry decides a call only while guest memory at its address still holds the words it records:
 * once the title has written anything else there, a call at that address scales what it finds,
 * with or without the entry. So when a new address would take the table past GE_CULL_SWEEP_AT
 * entries, the entries whose words are gone are dropped and the rest re-inserted in slot
 * order (deterministic). That changes the outcome of no call unless the title later puts those very
 * bits back at that address (package obligation (1) of contract 11.3.6 rules out restoring a
 * widened copy). A title that builds its matrices in per-frame scratch memory, at addresses that
 * move with whatever else the frame allocated, therefore reuses the room its earlier frames'
 * matrices took instead of filling the table.
 *
 * Only matrices whose widened words are all still in guest memory hold an entry. If more than
 * GE_CULL_SEEN of those exist at once, a new matrix is left alone (said once, and counted in
 * s_cull_untracked for the run report), never scaled untracked. A sweep runs at most once per
 * hook call, which bounds its cost to one scan per call while the table stays full (per call, not
 * per frame: a site the title reaches many times a frame pays for each). The guest runs between two
 * calls; a second sweep within one call could find only entries the call's own writes overwrote. */
typedef struct { uint32_t addr; uint32_t row[4]; } GeCullSeen;
static GeCullSeen s_cull_seen[GE_CULL_SEEN];
static uint32_t s_cull_live;   /* entries in use */
unsigned ge_wide_cull_table_live(void) { return s_cull_live; }

static uint32_t cull_find(uint32_t m) {   /* m's slot, the free slot m would take, or GE_CULL_SEEN if full */
    uint32_t slot = ((m >> 4) * 2654435761u) >> 20;   /* 12 bits */
    for (uint32_t probes = 0; probes < GE_CULL_SEEN; probes++) {
        if (s_cull_seen[slot].addr == 0u || s_cull_seen[slot].addr == m) return slot;
        slot = (slot + 1u) % GE_CULL_SEEN;
    }
    return GE_CULL_SEEN;
}

static void cull_sweep(void) {   /* drop the entries whose words the title has since overwritten */
    static GeCullSeen keep[GE_CULL_SEEN];
    uint32_t n = 0;
    for (uint32_t i = 0; i < GE_CULL_SEEN; i++) {
        const GeCullSeen *e = &s_cull_seen[i];
        if (e->addr == 0u) continue;
        /* The 64-byte span the entry passed when it was made is checked again here. An entry
         * whose span is not readable guest memory decides no later call and is dropped with the
         * overwritten ones. The words are read as a CPU load reads them: a matrix in VRAM the GPU
         * has drawn over since holds the GPU's words, collected first (#2302). */
        if (!sr_guest_span_readable(e->addr, 64u)) continue;
        uint32_t now[4];
        for (uint32_t k = 0; k < 4u; k++) (void)sr_guest_copy_in(&now[k], e->addr + 16u * k, sizeof now[k]);
        if (memcmp(now, e->row, sizeof now) == 0) keep[n++] = *e;
    }
    if (n == s_cull_live) return;   /* every entry still decides a call: nothing to drop */
    memset(s_cull_seen, 0, sizeof s_cull_seen);
    for (uint32_t j = 0; j < n; j++) s_cull_seen[cull_find(keep[j].addr)] = keep[j];
    s_cull_live = n;
}

void sr_enhancement_widen_clip_x(uint32_t base, const uint32_t *offsets, uint32_t count) {
    const int wing = s_wide_d;
    if (!s_cull_on || wing <= 0 || base == 0u || !offsets) return;
    const float inv = 480.0f / (480.0f + 2.0f * (float)wing);
    int swept = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t m = base + offsets[i];
        if (!sr_guest_span_writable_at(m, 64u, "clip_x_widen")) {
            static int reported;
            if (!reported) {
                reported = 1;
                fprintf(stderr, "clip_x_widen: matrix at 0x%08" PRIx32 " is outside guest RAM; left alone "
                                "(said once)\n", m);
            }
            continue;
        }
        /* The x output row of a column-major matrix: elements 0, 4, 8 and 12. The words are read
         * and stored as CPU loads and stores move them, so a matrix in VRAM the GPU has drawn over
         * is read as the GPU left it and the renderer hears of the store (#2302). */
        uint32_t row[4];
        for (uint32_t k = 0; k < 4u; k++) (void)sr_guest_copy_in(&row[k], m + 16u * k, sizeof row[k]);
        uint32_t slot = cull_find(m);
        if ((slot == GE_CULL_SEEN || s_cull_seen[slot].addr == 0u) && s_cull_live >= GE_CULL_SWEEP_AT &&
            !swept) {
            cull_sweep();   /* a new address: make room from the entries that no longer decide a call */
            swept = 1;
            slot = cull_find(m);
        }
        if (slot == GE_CULL_SEEN) {
            static int full_reported;
            if (!full_reported) {
                full_reported = 1;
                fprintf(stderr, "clip_x_widen: more than %u widened matrices are in guest memory at once; "
                                "the rest are left alone (said once)\n", GE_CULL_SEEN);
            }
            s_cull_untracked++;
            continue;
        }
        if (s_cull_seen[slot].addr == m && memcmp(s_cull_seen[slot].row, row, sizeof row) == 0)
            continue;   /* still the words this hook wrote: not rebuilt since, already widened */
        for (uint32_t k = 0; k < 4u; k++) {
            float v;
            memcpy(&v, &row[k], sizeof v);
            v *= inv;
            memcpy(&row[k], &v, sizeof v);
            (void)sr_guest_copy_out(m + 16u * k, &row[k], sizeof row[k]);
        }
        if (s_cull_seen[slot].addr == 0u) s_cull_live++;
        s_cull_seen[slot].addr = m;
        memcpy(s_cull_seen[slot].row, row, sizeof row);
        s_cull_calls++;
    }
}

void ge_wide_note_display(uint32_t fb_addr) {
    if (!s_wide_d || !fb_addr) return;
    const uint32_t fb = ge_wide_norm(fb_addr);
    for (int i = 0; i < GE_WIDE_SLOTS; i++)
        if (s_wide_slot[i].fb == fb) { s_wide_last = i; return; }
    /* A new display buffer replaces the one not displayed last (double buffering keeps both). */
    const int i = (s_wide_last + 1) % GE_WIDE_SLOTS;
    wide_clear_slot(&s_wide_slot[i]);
    s_wide_slot[i].fb = fb;
    s_wide_last = i;
}

int ge_wide_drawn(uint32_t fb_addr) {
    const GeWideSlot *w = s_wide_d ? wide_slot_for(ge_wide_norm(fb_addr)) : NULL;
    return w && w->drawn;
}

void ge_wide_shown(uint32_t fb_addr) {
    GeWideSlot *w = s_wide_d ? wide_slot_for(ge_wide_norm(fb_addr)) : NULL;
    if (w) w->stale = 1;
}

int ge_wide_picture(uint32_t fb_addr, const uint32_t *frame, uint32_t *out,
                    uint32_t (*convert)(uint32_t word, int fmt)) {
    const int d = s_wide_d;
    if (!d || !frame || !out || !convert) return 0;
    const int cols = 480 + 2 * d;
    const GeWideSlot *w = wide_slot_for(ge_wide_norm(fb_addr));
    const uint32_t *cv = w && w->drawn ? w->color : NULL;
    const int fmt = w ? w->fmt : 3;
    for (int y = 0; y < 272; y++) {
        uint32_t *row = out + (size_t)y * (size_t)cols;
        const uint32_t *crow = cv ? cv + (size_t)y * GE_WIDE_CANVAS_W : NULL;
        for (int x = 0; x < d; x++) {
            row[x] = crow ? convert(crow[x], fmt) : 0u;
            row[d + 480 + x] = crow ? convert(crow[d + x], fmt) : 0u;
        }
        memcpy(row + d, frame + (size_t)y * 480u, 480u * sizeof *row);
    }
    return cols;
}

uint32_t ge_wide_epoch(uint32_t fb_addr) {
    const GeWideSlot *w = s_wide_d ? wide_slot_for(ge_wide_norm(fb_addr)) : NULL;
    return w ? w->epoch : 0u;
}

const uint32_t *ge_wide_canvas(uint32_t fb_addr, int *fmt) {
    const GeWideSlot *w = s_wide_d ? wide_slot_for(ge_wide_norm(fb_addr)) : NULL;
    if (!w || !w->color) return NULL;
    if (fmt) *fmt = w->fmt;
    return w->color;
}

typedef struct { float basis[4], deriv[4]; } PatchWeight;

static void bezier_weight(float t, PatchWeight *w) {
    float s=1.0f-t,s2=s*s,t2=t*t;
    w->basis[0]=s2*s;w->basis[1]=3.0f*t*s2;w->basis[2]=3.0f*t2*s;w->basis[3]=t2*t;
    w->deriv[0]=-3.0f*s2;w->deriv[1]=9.0f*t2-12.0f*t+3.0f;
    w->deriv[2]=3.0f*(2.0f-3.0f*t)*t;w->deriv[3]=3.0f*t2;
}

/* Scalar form of PPSSPP Spline3DWeight::CalcWeights, including open edge knots. One patch open at
 * both edges has the knots 0,0,0,0,1,1,1,1, whose basis is the Bezier one, and a PSP draws it as
 * that Bezier patch (#5689). bezier_weight gives its exact bits; the edge cases below each
 * assume a neighbouring patch and would leave d41 at 1/2 instead of 1. */
static void spline_weight(int patch,int tile,int tess,int patches,int type,PatchWeight *w) {
    if(patches==1&&(type&3)==3){bezier_weight((float)tile/(float)tess,w);return;}
    float d30=1.0f/3.0f,d41=1.0f/3.0f,d52=1.0f/3.0f,d31=0.5f,d42=0.5f,d32=1.0f;
    if(type&1){if(patch==0){d30=1.0f;d41=0.5f;d31=1.0f;}else if(patch==1)d30=0.5f;}
    if(type&2){if(patch==patches-1){d41=0.5f;d52=1.0f;d42=1.0f;}else if(patch==patches-2)d52=0.5f;}
    float knots[3]={(float)patch-2.0f,(float)patch-1.0f,(float)patch};
    if(type&1)for(int i=0;i<3;i++){int k=patch+i;if(k==0||k==1)knots[i]=0.0f;}
    float t=(float)(patch*tess+tile)/(float)tess;
    float t0=t-knots[0],t1=t-knots[1],t2=t-knots[2];
    float f30=t0*d30,f41=t1*d41,f52=t2*d52,f31=t1*d31,f42=t2*d42,f32=t2*d32;
    float a=(1.0f-f30)*(1.0f-f31),b=f31*f41,c=(1.0f-f41)*(1.0f-f42),d=f42*f52;
    w->basis[0]=a*(1.0f-f32);w->basis[1]=1.0f-a-b+(a+b+c-1.0f)*f32;
    w->basis[2]=b+(1.0f-b-c-d)*f32;w->basis[3]=d*f32;
    float i1=(1.0f-f31)*(1.0f-f32),i2=f31*(1.0f-f32)+(1.0f-f42)*f32,i3=f42*f32;
    float f130=i1*d30,f241=i2*d41,f352=i3*d52;
    w->deriv[0]=-3.0f*f130;w->deriv[1]=3.0f*(f130-f241);
    w->deriv[2]=3.0f*(f241-f352);w->deriv[3]=3.0f*f352;
}

static void patch_eval(const ModelVtx *cp,int row_stride,const PatchWeight *wu,
                       const PatchWeight *wv,int gen_uv,float gu,float gv,ModelVtx *m) {
    /* The PSP rounds patch RGB up before rasterization. See pspautotests c7536502
     * primitives/bezier and spline, patches 6 and 7 (147.42 -> 148, 223.125 -> 224).
     * Sum differences so a constant channel stays exact even when the weights drift. */
    float p[7]={0},du[3]={0},dv[3]={0};memset(m,0,sizeof(*m));
    for(int v=0;v<4;v++)for(int u=0;u<4;u++){
        const ModelVtx *q=&cp[v*row_stride+u];float k=wu->basis[u]*wv->basis[v];
        p[0]+=q->x*k;p[1]+=q->y*k;p[2]+=q->z*k;p[3]+=(float)(q->r-cp->r)*k;
        p[4]+=(float)(q->g-cp->g)*k;p[5]+=(float)(q->b-cp->b)*k;p[6]+=(float)q->a*k;
        if(!gen_uv){m->u+=q->u*k;m->v+=q->v*k;}
        float ku=wu->deriv[u]*wv->basis[v],kv=wu->basis[u]*wv->deriv[v];
        du[0]+=q->x*ku;du[1]+=q->y*ku;du[2]+=q->z*ku;
        dv[0]+=q->x*kv;dv[1]+=q->y*kv;dv[2]+=q->z*kv;
    }
    m->x=p[0];m->y=p[1];m->z=p[2];
    m->r=clamp8(cp->r+(int)ceilf(p[3]));m->g=clamp8(cp->g+(int)ceilf(p[4]));
    m->b=clamp8(cp->b+(int)ceilf(p[5]));m->a=clamp8((int)p[6]);
    if(gen_uv){m->u=gu;m->v=gv;}
    m->nx=du[1]*dv[2]-du[2]*dv[1];m->ny=du[2]*dv[0]-du[0]*dv[2];m->nz=du[0]*dv[1]-du[1]*dv[0];
    float nl=sqrtf(m->nx*m->nx+m->ny*m->ny+m->nz*m->nz);
    if(nl>0.0f){m->nx/=nl;m->ny/=nl;m->nz/=nl;}else{m->nx=0;m->ny=0;m->nz=1;}
    if(ge.patch_facing&1){m->nx=-m->nx;m->ny=-m->ny;m->nz=-m->nz;}
}

/* Patch/spline tessellation has no CVtx::nf verdict to consult in through mode (the
 * control-point evaluation writes the screen position straight into a Vtx), so the
 * fail-closed non-finite rule is applied here with the same predicate the GPU capture
 * seam uses (ge_vtx_finite): every acceptance test around this code compares false
 * against NaN, so a non-finite position would otherwise reach BOTH rasterizers as an
 * unbounded primitive. */
static int model_to_through(const ModelVtx *m,Vtx *v){
    if(!(isfinite(m->x)&&isfinite(m->y)&&isfinite(m->z))){
        s_stat.nonfinite++;return 0;
    }
    v->x=m->x;v->y=m->y;v->z=m->z;v->rw=1;v->u=m->u;v->v=m->v;v->fog=1;v->proj=0;v->rq=1;v->highlight=0u;
    v->r=m->r;v->g=m->g;v->b=m->b;v->a=m->a;
    return 1;
}

static void submit_model_triangle(const ModelVtx *a,const ModelVtx *b,const ModelVtx *c,int through){
    if(through){Vtx x,y,z;if(!model_to_through(a,&x)||!model_to_through(b,&y)||!model_to_through(c,&z))return;raster_tri_and_wings(&x,&y,&z,0);return;}
    CVtx cv[3],cl[4];transform_model_vtx_clip(a,&cv[0]);transform_model_vtx_clip(b,&cv[1]);transform_model_vtx_clip(c,&cv[2]);
    const int swapped=ge.cull_enable&&!ge.clear&&(ge.cull&1)==0;
    if(swapped){CVtx t=cv[0];cv[0]=cv[1];cv[1]=t;}
    /* Non-finite first, exactly as the triangle path above: a NaN clip position, screen
     * position or lit colour passes every test below. */
    if(cv[0].nf||cv[1].nf||cv[2].nf){s_stat.nonfinite++;return;}
    if(cv[0].oor||cv[1].oor||cv[2].oor||(cv[0].cw<0&&cv[1].cw<0&&cv[2].cw<0))return;
    if(outside_xy(&cv[0]) & outside_xy(&cv[1]) & outside_xy(&cv[2]))return;
    int zp=cv[0].ozp+cv[1].ozp+cv[2].ozp,zn=cv[0].ozn+cv[1].ozn+cv[2].ozn;
    const int whole=tri_unclipped(cv);
    if((!ge.depth_clip&&!whole&&zp+zn>0)||zp>=3||zn>=3)return;
    if(whole||(clip_d_nearz(&cv[0])>=0&&clip_d_nearz(&cv[1])>=0&&clip_d_nearz(&cv[2])>=0)){
        if(!tri_projectable(cv))return;
        Vtx x,y,z;project_corner_cvtx(&cv[0],&x);project_corner_cvtx(&cv[1],&y);project_corner_cvtx(&cv[2],&z);raster_tri_and_wings(&x,&y,&z,1);
    }else{
        int tri[2][3],tris;const int n=clip_near_tris(cv,swapped,cl,tri,&tris);Vtx p[4];int bad[4]={1,1,1,1};
        for(int i=0;i<n&&i<4;i++){bad[i]=cl[i].nf||cl[i].cw<=NEAR_W||clip_vtx_out_of_range(&cl[i]);if(!bad[i])project_corner_cvtx(&cl[i],&p[i]);}
        for(int i=0;i<tris;i++)if(!bad[tri[i][0]]&&!bad[tri[i][1]]&&!bad[tri[i][2]])raster_tri_and_wings(&p[tri[i][0]],&p[tri[i][1]],&p[tri[i][2]],1);
    }
}

static void submit_model_line(const ModelVtx *a,const ModelVtx *b,int through){
    if(through){Vtx x,y;if(!model_to_through(a,&x)||!model_to_through(b,&y))return;draw_line_vtx(&x,&y,0);return;}
    CVtx x,y;transform_model_vtx_clip(a,&x);transform_model_vtx_clip(b,&y);
    if(x.nf||y.nf){s_stat.nonfinite++;return;}
    if(x.oor||y.oor||(x.cw<0&&y.cw<0))return;
    if(outside_xy(&x) & outside_xy(&y))return;
    float dx=clip_d_nearz(&x),dy=clip_d_nearz(&y);
    if(dx<0&&dy<0)return;
    if(dx<0){CVtx t;clip_lerp_cvtx(&x,&y,dx/(dx-dy),&t);x=t;}
    else if(dy<0){CVtx t;clip_lerp_cvtx(&y,&x,dy/(dy-dx),&t);y=t;}
    if(x.cw<=NEAR_W||y.cw<=NEAR_W||clip_vtx_out_of_range(&x)||clip_vtx_out_of_range(&y))return;
    Vtx vx,vy;project_line_cvtx(&x,&vx);project_line_cvtx(&y,&vy);draw_line_vtx(&vx,&vy,1);
}

static void submit_model_point(const ModelVtx *a,int through){
    if(through){Vtx v;if(!through_points_drawn()||!model_to_through(a,&v))return;draw_point_vtx(&v,0);return;}
    CVtx c;transform_model_vtx_clip(a,&c);
    if(c.nf){s_stat.nonfinite++;return;}
    if(c.cw<=NEAR_W||c.oor||outside_xy(&c)||(!ge.depth_clip&&(c.ozp||c.ozn)))return;
    Vtx v;project_cvtx(&c,&v);draw_point_vtx(&v,1);
}

/* Draws made with mip sampling enabled (#1373): a textured, non-clear draw whose TEXFILTER has a
 * mip filter and whose TEXMODE highest level is above 0 (ge_tex_mip_active, the predicate both the
 * software sampler and the Vulkan texture cache use). This says the title enables mipmapping, not
 * that a level above 0 was picked: a constant level 0 or a magnified draw counts too. Every route
 * that textures calls it before it rasterizes: PRIM (draw_prim), BEZIER and SPLINE (draw_patch)
 * and immediate vertices (ge_imm_draw). The count covers the whole run on the GE thread, like the
 * g_ge_list_* counters, and is not reset per list. The first such draw prints one line;
 * g_ge_mip_lines_printed says how many lines were printed (0 or 1). */
unsigned long g_ge_mip_draws = 0;
unsigned long g_ge_mip_lines_printed = 0;

static void ge_note_mip_draw(void) {
    if (!ge.tex_enable || !ge.tex_addr || ge.clear || !ge_tex_mip_active(&ge)) return;
    g_ge_mip_draws++;
    if (g_ge_mip_lines_printed) return;
    g_ge_mip_lines_printed++;
    fprintf(stderr, "GE mip: first draw with mip sampling enabled at frame %" PRIu32
            ", highest level %" PRIu32 ", filter 0x%" PRIx32 ", level mode %" PRIu32
            ", bias %d/16 (#1373)\n",
            s_ge_frame, ge.tex_max_level, ge.tex_filter, ge.tex_level_mode,
            (int)(ge.tex_lod_bias * 16.0f));
}

/* ---- finer Bezier and spline patches (#2053, ENHANCEMENT_CONTRACT.md 10.14) ----------------
 *
 * An Ace Mode part, the tess key of the SR_ACE launch line (off by default): draw_patch multiplies the guest's U and V division of a triangle patch by
 * an integer factor F after the PSP's own vertex cap has set them, so every vertex of the PSP's
 * grid is still evaluated at bit-identical parameters ((k*F)/(n*F) rounds as k/n does), and the
 * patch edges and corners, the only vertices neighbouring patches share, are the PSP's. Line and
 * point patches keep the PSP's division (a finer wireframe or point grid is not a smoother
 * surface). While the finer grid would pass GE_PATCH_TESS_MAX_VERTS, F drops along a divisor
 * chain (4, 2, 1 or 3, 1), so a draw the cap lowers still has every edge vertex of its coarser
 * grid on its finer neighbours' edges. The finer side's extra edge vertices can still leave a
 * crack against a lowered neighbour, which is why such a draw is counted (s_patch_capped) and the
 * run's `PATCH_TESS: exit` line reports the count.
 * It alters GE timing (SR_GE_TIMING): with the model on, ge_time_patch charges a patch by the points of the grid it
 * is drawn with, and raster_tri every triangle whose pixels cost more than its share of that, the finer ones
 * included. So a factor F on division d costs what division d*F costs, not what the PSP's d costs: a small patch
 * costs more, and a large one more or less, as its rows get shorter. List completion, sceGeDrawSync, sceGeListSync and the
 * finish interrupt move with it. With the model off the extra triangles cost host time only. Off (F = 1) is the PSP's path exactly. */
#define GE_PATCH_TESS_MAX 4
#define GE_PATCH_TESS_MAX_VERTS 262144u
static int s_patch_tess = 1;
static unsigned long long s_patch_quads, s_patch_capped;
static int s_patch_exit_hooked;

int ge_patch_tess_set(int factor) {
    s_patch_tess = factor >= 1 && factor <= GE_PATCH_TESS_MAX ? factor : 1;
    return s_patch_tess;
}

void ge_patch_tess_counts(unsigned long long *quads, unsigned long long *capped) {
    if (quads) *quads = s_patch_quads;
    if (capped) *capped = s_patch_capped;
}

/* The run's end: what the feature drew, and how many draws the vertex cap lowered (each such draw
 * can leave a crack against a neighbour drawn at the full factor). */
void ge_patch_tess_exit_report(void) {
    fprintf(stderr, "PATCH_TESS: exit (quads=%llu, capped_draws=%llu)\n", s_patch_quads, s_patch_capped);
}

int ge_patch_tess_init(int factor) {
    s_patch_tess = 1;
    if (factor < 2 || factor > GE_PATCH_TESS_MAX) return 1;
    s_patch_tess = factor;
    if (!s_patch_exit_hooked) {
        s_patch_exit_hooked = 1;
        sr_at_process_end(ge_patch_tess_exit_report);
    }
    fprintf(stderr, "PATCH_TESS: on (factor=%d, at most %u vertices a patch draw)\n", factor, GE_PATCH_TESS_MAX_VERTS);
    fprintf(stderr, "PATCH_TESS: guest-visible and alters GE timing under SR_GE_TIMING=1, on through the "
                    "tess key of the SR_ACE launch line; off by default until the runs of contract section "
                    "11.2 item 4 exist (each present commits the frame to guest VRAM; see the contract's \"Finer "
                    "Bezier and Spline Patches\" entry)\n");
    return factor;
}

/* A patch draw whose working buffers cannot be allocated draws nothing: each is counted
 * (ge_patch_alloc_failures) and the first is named with what it asked for. */
static unsigned long long s_patch_alloc_failed;

unsigned long long ge_patch_alloc_failures(void) { return s_patch_alloc_failed; }

static void ge_patch_alloc_failed(int spline, int nu, int nv, int tu, int tv, const char *what,
                                  size_t bytes) {
    if (s_patch_alloc_failed++ == 0)
        fprintf(stderr, "GE: draw_patch (%s, %dx%d control points, division %dx%d) could not "
                "allocate %zu bytes for its %s; the patch is not drawn [reported once, counted]\n",
                spline ? "SPLINE" : "BEZIER", nu, nv, tu, tv, bytes, what);
}

static void draw_patch(uint32_t op,int spline){
    int nu=(int)(op&255),nv=(int)((op>>8)&255);
    VFmt vf;decode_vtype(ge.vtype,&vf);int idxfmt=(int)((ge.vtype>>11)&3),count=nu*nv;
    uint32_t vbase=ge.vaddr,ibase=ge.iaddr;
    if(idxfmt)ge.iaddr+=(uint32_t)(count<<(idxfmt-1));else ge.vaddr+=(uint32_t)(count*vf.stride);
    if(nu<4||nv<4)return;
    ge_note_mip_draw();
    ge_note_scanout_draw();
    if (sr_perf_enabled) sr_perf_note_render(ge.fbp, 1u);
    ModelVtx *all=(ModelVtx*)malloc((size_t)count*sizeof(*all));
    if(!all){
        ge_patch_alloc_failed(spline,nu,nv,(int)(ge.patch_division&0x7F),(int)((ge.patch_division>>8)&0x7F),
                              "control points",(size_t)count*sizeof(*all));
        return;
    }
    for(int i=0;i<count;i++)decode_model_vtx(prim_vtx_addr(vbase,ibase,idxfmt,i,vf.stride),&vf,&all[i]);
    carry_vertex(vbase, ibase, idxfmt, count, &vf);
    int pu=spline?nu-3:(nu-1)/3,pv=spline?nv-3:(nv-1)/3;
    int tu=(int)(ge.patch_division&0x7F),tv=(int)((ge.patch_division>>8)&0x7F);if(tu<1)tu=1;if(tv<1)tv=1;
    for(;;){uint64_t n=spline?(uint64_t)(pu*tu+1)*(uint64_t)(pv*tv+1):(uint64_t)(tu+1)*(tv+1)*pu*pv;
        if(n<=65535u||(tu==1&&tv==1))break;
        if(tu>1)tu--;
        if(tv>1)tv--;
    }
    int prim=(int)(ge.patch_primitive&3),typeu=(int)((op>>16)&3),typev=(int)((op>>18)&3);
    /* #2053: the host factor, on the PSP's capped division, for triangle patches only. */
    if(s_patch_tess>1&&prim==0){
        int f=s_patch_tess;
        for(;f>1;f=(f&1)?1:f/2){uint64_t fu=(uint64_t)tu*(uint64_t)f,fv=(uint64_t)tv*(uint64_t)f;
            uint64_t n=spline?((uint64_t)pu*fu+1u)*((uint64_t)pv*fv+1u):(fu+1u)*(fv+1u)*(uint64_t)pu*(uint64_t)pv;
            if(n<=GE_PATCH_TESS_MAX_VERTS)break;}
        if(f<s_patch_tess)s_patch_capped++;
        tu*=f;tv*=f;
    }
    if(s_ge_timing_model)ge_time_patch(&vf,pu*pv,tu,tv,prim);
    /* Each grid vertex is evaluated once: the u weights of a patch's tu+1 columns are computed
     * once per patch, and two rows of evaluated vertices (the tile row's top and bottom edges)
     * are kept, so a tile reads its four corners from them. Every corner is evaluated with the
     * same weights and parameters a per-tile evaluation gave it, so the vertices are the same. */
    PatchWeight *wu=(PatchWeight*)malloc((size_t)(tu+1)*sizeof(*wu));
    ModelVtx *rows=(ModelVtx*)malloc((size_t)(tu+1)*2u*sizeof(*rows));
    if(!wu||!rows){
        if(!wu)ge_patch_alloc_failed(spline,nu,nv,tu,tv,"u weights",(size_t)(tu+1)*sizeof(*wu));
        else ge_patch_alloc_failed(spline,nu,nv,tu,tv,"vertex rows",(size_t)(tu+1)*2u*sizeof(*rows));
        free(wu);free(rows);free(all);return;
    }
    s_patch_quads+=(unsigned long long)pu*(unsigned long long)pv*(unsigned long long)tu*(unsigned long long)tv;
    const int gen=vf.tc_off<0;
    for(int py=0;py<pv;py++)for(int px=0;px<pu;px++){
        int base=(spline?py:py*3)*nu+(spline?px:px*3);
        for(int x=0;x<=tu;x++){
            if(spline)spline_weight(px,x,tu,pu,typeu,&wu[x]);
            else bezier_weight((float)x/tu,&wu[x]);
        }
        ModelVtx *top=rows,*bottom=rows+tu+1;
        PatchWeight vy;
        if(spline)spline_weight(py,0,tv,pv,typev,&vy);else bezier_weight((float)0/tv,&vy);
        for(int x=0;x<=tu;x++)
            patch_eval(all+base,nu,&wu[x],&vy,gen,(float)px+(float)x/tu,(float)py+(float)0/tv,&top[x]);
        for(int y=0;y<tv;y++){
            if(spline)spline_weight(py,y+1,tv,pv,typev,&vy);else bezier_weight((float)(y+1)/tv,&vy);
            for(int x=0;x<=tu;x++)
                patch_eval(all+base,nu,&wu[x],&vy,gen,(float)px+(float)x/tu,(float)py+(float)(y+1)/tv,&bottom[x]);
            /* pspautotests c7536502 primitives/{bezier,spline}, patches 6 and 7:
             * four divisions give five points on each axis. Visit shared edges once. */
            if(prim>=2){
                int width=tu+(px==pu-1);
                for(int x=0;x<width;x++)submit_model_point(&top[x],vf.through);
                if(y==tv-1&&py==pv-1)
                    for(int x=0;x<width;x++)submit_model_point(&bottom[x],vf.through);
            }else for(int x=0;x<tu;x++){
                const ModelVtx *q0=&top[x],*q1=&top[x+1],*q2=&bottom[x],*q3=&bottom[x+1];
                if(prim==0){submit_model_triangle(q0,q2,q1,vf.through);submit_model_triangle(q1,q2,q3,vf.through);}
                else{submit_model_line(q0,q2,vf.through);submit_model_line(q1,q3,vf.through);submit_model_line(q1,q2,vf.through);}
            }
            ModelVtx *t=top;top=bottom;bottom=t;
        }
    }
    free(rows);
    free(wu);
    free(all);
}

/* ---- GPU transform and lighting (#318, ge_shared.h GeTnlPrim) ----
 *
 * draw_prim offers a transform-mode triangle PRIM to the backend's tnl_prim hook when
 * ge_tnl_try_prim proves that the backend's vertex shader, repeating transform_model_vtx_clip,
 * project_corner_cvtx and the backend's own vertex capture, reaches the rasterizer with the bits this
 * file would give it. Everything below either establishes that or declines, and a declined PRIM
 * takes the CPU path exactly as before. */
static int s_tnl_on = -1;                   /* SR_GPU_TNL=1, read once */
static unsigned long long s_tnl_taken, s_tnl_cpu;
static unsigned long long s_tnl_why[GE_TNL_WHY_COUNT];   /* s_tnl_cpu, by reason */
/* The same counts for the current SR_GESTAT window: cleared by each GESTAT-TNL line, and
 * independent of the resets of ge_tnl_counts and ge_tnl_reason_counts. */
static struct {
    unsigned long long taken, cpu, why[GE_TNL_WHY_COUNT];
} s_tnl_window;
static GeTnlVtx *s_tnl_refs;
static uint32_t *s_tnl_tri;
static uint32_t s_tnl_refs_cap, s_tnl_tri_cap;

void ge_tnl_set_enabled(int on) { s_tnl_on = on; }

static void tnl_counts_reset(void) {
    s_tnl_taken = s_tnl_cpu = 0;
    memset(s_tnl_why, 0, sizeof(s_tnl_why));
}

void ge_tnl_counts(unsigned long long *taken, unsigned long long *cpu, int reset) {
    if (taken) *taken = s_tnl_taken;
    if (cpu) *cpu = s_tnl_cpu;
    if (reset) tnl_counts_reset();
}

void ge_tnl_reason_counts(unsigned long long out[GE_TNL_WHY_COUNT], int reset) {
    if (out) memcpy(out, s_tnl_why, sizeof(s_tnl_why));
    if (reset) tnl_counts_reset();
}

const char *ge_tnl_reason_name(int why) {
    static const char *const names[GE_TNL_WHY_COUNT] = {
        "clear", "flat", "diagnostic", "texgen", "matrix", "viewport", "texcoord", "fog",
        "light", "alloc", "vertex", "clip", "backend",
    };
    return why >= 0 && why < GE_TNL_WHY_COUNT ? names[why] : NULL;
}

/* SR_GESTAT's GESTAT-TNL line, while the route is on: the census of the window it closes, like
 * the window's other GESTAT lines; the window's counts then start over. */
static void tnl_gestat_print(uint32_t frame) {
    if (s_tnl_on != 1) return;
    char why[512];
    size_t at = 0;
    why[0] = 0;
    for (int i = 0; i < GE_TNL_WHY_COUNT && at < sizeof(why); i++) {
        int n = snprintf(why + at, sizeof(why) - at, " %s=%llu", ge_tnl_reason_name(i),
                         s_tnl_window.why[i]);
        if (n < 0) break;
        at += (size_t)n;
    }
    fprintf(stderr, "GESTAT-TNL f=%" PRIu32 " taken=%llu cpu=%llu:%s\n", frame,
            s_tnl_window.taken, s_tnl_window.cpu, why);
    memset(&s_tnl_window, 0, sizeof(s_tnl_window));
}

/* A PRIM keeps ge.c's T&L for reason `why`. */
static void tnl_decline(int why) {
    s_tnl_cpu++;
    s_tnl_why[why]++;
    s_tnl_window.cpu++;
    s_tnl_window.why[why]++;
}

int ge_tnl_enabled(void) {
    if (s_tnl_on < 0) {
        const char *on = getenv("SR_GPU_TNL");
        s_tnl_on = on && strcmp(on, "1") == 0;
    }
    return s_tnl_on;
}

/* 0, or a normal number of magnitude 2^-40..2^40: the range in which no product or sum the
 * shader forms from these inputs can overflow or become subnormal (a GPU may flush a subnormal
 * to zero where the host keeps it). */
static int tnl_num_ok(float f) {
    if (f == 0.0f) return 1;
    float a = fabsf(f);
    return a >= 0x1p-40f && a <= 0x1p40f;
}

static int tnl_nums_ok(const float *f, int n) {
    for (int i = 0; i < n; i++)
        if (!tnl_num_ok(f[i])) return 0;
    return 1;
}

/* State that changes nothing per vertex: the parts of the PRIM's state the shader supports.
 * Returns -1 when the shader supports it, else the first GeTnlReason that rules it out. The
 * caller offers only transform-mode triangle PRIMs (draw_prim), so the type and through-mode
 * tests are guards that do not fire there. */
static int tnl_state_why(int type, const VFmt *vf) {
    if (type < 3 || type > 5 || vf->through || ge.clear) return GE_TNL_WHY_CLEAR;
    if (!ge.shade_gouraud) return GE_TNL_WHY_FLAT;
    if (s_ge_timing_model || s_texcache_on || s_rtrace > 0 || s_primitive_profile > 0) return GE_TNL_WHY_DIAGNOSTIC;
    if (ge.tex_enable && (ge.tex_map_mode & 3u) != 0u) return GE_TNL_WHY_TEXGEN;
    /* The optional vertex shader adds w at full precision. Transform these on the CPU. */
    if (translated_w(ge.proj)) return GE_TNL_WHY_MATRIX_RANGE;
    if (!tnl_nums_ok(ge.world, 12) || !tnl_nums_ok(ge.view, 12) || !tnl_nums_ok(ge.proj, 16))
        return GE_TNL_WHY_MATRIX_RANGE;
    if (vf->w_n && !tnl_nums_ok(ge.bone, 12 * vf->w_n)) return GE_TNL_WHY_MATRIX_RANGE;
    for (int i = 0; i < 6; i++)
        if (!tnl_num_ok(decode_float24(ge.viewport_raw[i]))) return GE_TNL_WHY_VIEWPORT_RANGE;
    float tex[4] = { ge.tex_scale_u, ge.tex_scale_v, ge.tex_off_u, ge.tex_off_v };
    if (!tnl_nums_ok(tex, 4)) return GE_TNL_WHY_TEXCOORD_RANGE;
    if (ge.fog_enable && !ge_env_nofog()) {
        /* An infinite or NaN end is a constant factor and an infinite or NaN slope is
         * rewritten (transform_model_vtx_clip); a finite one has to be in range. */
        if (isfinite(ge.fog_end) && !tnl_num_ok(ge.fog_end)) return GE_TNL_WHY_FOG_RANGE;
        if (isfinite(ge.fog_end) && isfinite(ge.fog_slope) && !tnl_num_ok(ge.fog_slope))
            return GE_TNL_WHY_FOG_RANGE;
    }
    if (ge.lighting_enable && !ge_env_nolight()) {
        for (int i = 0; i < GE_TNL_LIGHTS; i++) {
            if (!ge.light_on[i]) continue;
            if (!tnl_nums_ok(ge.light_pos[i], 3) || !tnl_nums_ok(ge.light_att[i], 3))
                return GE_TNL_WHY_LIGHT_RANGE;
            const LightConst *l = &light_consts()->light[i];
            if (l->spot && (!tnl_nums_ok(l->dir, 3) || !tnl_num_ok(l->spot_cut))) return GE_TNL_WHY_LIGHT_RANGE;
        }
    }
    return -1;
}

/* Half a float ulp of 1: rounding a result r moves it by at most TNL_ULP * |r|. */
#define TNL_ULP 0x1p-24

/* Bound on the float error of one row of mat43_mul or mat44_mul, m0 x + m1 y + m2 z + m3 summed
 * left to right (the coefficients are `stride` apart), over inputs of magnitude at most mag[],
 * each already off by at most err[], and an exact result of magnitude at most `out`. Each
 * product and each partial sum rounds once. A large m3 that cancels the sum leaves `out` small
 * but not the partial sums, which is why the error can be large beside the result (#5437). The
 * 1 percent covers the second-order terms. */
static double tnl_row_err(const float *m, int stride, const double mag[3], const double err[3], double out) {
    double p[3], in = 0.0;
    for (int k = 0; k < 3; k++) {
        p[k] = fabs((double)m[k * stride]) * mag[k];
        in += fabs((double)m[k * stride]) * err[k];
    }
    return 1.01 * (in + TNL_ULP * ((p[0] + p[1] + p[2]) + (p[0] + p[1]) + (p[0] + p[1] + p[2]) + out));
}

/* Corner test of the PRIM's position bound. lo/hi bound the positions the T&L transforms
 * (skinned when the format has weights) in exact arithmetic, and perr the float error those
 * positions already carry. Every tested quantity is affine in the position or a ratio of affine
 * ones with cw > 0, so its extremes over the box are at corners. The T&L works in float, so the
 * bound of its rounding (tnl_row_err, stage by stage) then has to keep every vertex inside the
 * same limits, and `box` is widened by it. */
static int tnl_corners_ok(const double lo[3], const double hi[3], const double perr[3], float box[4],
                          int *check_vertices) {
    const double vxs = decode_float24(ge.viewport_raw[0]), vys = decode_float24(ge.viewport_raw[1]);
    const double vzs = decode_float24(ge.viewport_raw[2]), vxc = decode_float24(ge.viewport_raw[3]);
    const double vyc = decode_float24(ge.viewport_raw[4]), vzc = decode_float24(ge.viewport_raw[5]);
    const double offx = (double)(ge.offsetx & 0xFFFF) / 16.0, offy = (double)(ge.offsety & 0xFFFF) / 16.0;
    /* Over the corners: the largest magnitudes of the world, view and clip position and of
     * clip / w, the smallest w, and the range of the screen position before the offset. */
    double wmag[3] = { 0, 0, 0 }, emag[3] = { 0, 0, 0 }, cmag[4] = { 0, 0, 0, 0 }, nmag[3] = { 0, 0, 0 };
    double cwmin = HUGE_VAL;
    double s0[3] = { HUGE_VAL, HUGE_VAL, HUGE_VAL }, s1[3] = { -HUGE_VAL, -HUGE_VAL, -HUGE_VAL };
    for (int k = 0; k < 8; k++) {
        double p[3] = { (k & 1) ? hi[0] : lo[0], (k & 2) ? hi[1] : lo[1], (k & 4) ? hi[2] : lo[2] };
        double w[3], e[3], c[4];
        for (int a = 0; a < 3; a++)
            w[a] = (double)ge.world[a] * p[0] + (double)ge.world[3 + a] * p[1] +
                   (double)ge.world[6 + a] * p[2] + (double)ge.world[9 + a];
        for (int a = 0; a < 3; a++) {
            if (!(fabs(w[a]) <= 0x1p40)) return 0;
            e[a] = (double)ge.view[a] * w[0] + (double)ge.view[3 + a] * w[1] +
                   (double)ge.view[6 + a] * w[2] + (double)ge.view[9 + a];
        }
        for (int a = 0; a < 4; a++)
            c[a] = (double)ge.proj[a] * e[0] + (double)ge.proj[4 + a] * e[1] +
                   (double)ge.proj[8 + a] * e[2] + (double)ge.proj[12 + a];
        if (!(c[3] >= 1e-2) || !(c[2] + c[3] >= 1e-3 * c[3]) || !(fabs(c[2] / c[3]) <= 0.999))
            return 0;
        const double scr[3] = { c[0] * vxs / c[3] + vxc, c[1] * vys / c[3] + vyc, c[2] * vzs / c[3] + vzc };
        if (!(scr[0] >= 8.0 && scr[0] <= 4088.0 && scr[1] >= 8.0 && scr[1] <= 4088.0)) return 0;
        if (!ge.depth_clip && !(scr[2] >= 8.0 && scr[2] <= 65528.0)) return 0;
        for (int a = 0; a < 3; a++) {
            wmag[a] = fmax(wmag[a], fabs(w[a]));
            emag[a] = fmax(emag[a], fabs(e[a]));
            nmag[a] = fmax(nmag[a], fabs(c[a] / c[3]));
            s0[a] = fmin(s0[a], scr[a]); s1[a] = fmax(s1[a], scr[a]);
        }
        for (int a = 0; a < 4; a++) cmag[a] = fmax(cmag[a], fabs(c[a]));
        cwmin = fmin(cwmin, c[3]);
    }
    double pmag[3], werr[3], eerr[3], cerr[4], serr[3];
    for (int a = 0; a < 3; a++) pmag[a] = fmax(fabs(lo[a]), fabs(hi[a]));
    for (int a = 0; a < 3; a++) werr[a] = tnl_row_err(ge.world + a, 3, pmag, perr, wmag[a]);
    for (int a = 0; a < 3; a++) eerr[a] = tnl_row_err(ge.view + a, 3, wmag, werr, emag[a]);
    for (int a = 0; a < 4; a++) cerr[a] = tnl_row_err(ge.proj + a, 4, emag, eerr, cmag[a]);
    if (!(cwmin - cerr[3] > NEAR_W)) return 0;
    const double vps[3] = { vxs, vys, vzs };
    for (int a = 0; a < 3; a++) {
        /* (c + dc) / (w + dw) - c / w, then the rounding of the reciprocal, the two products,
         * the centre's sum and the offset's. */
        const double nerr = (cerr[a] + nmag[a] * cerr[3]) / (cwmin - cerr[3]);
        const double limit = a < 2 ? 4096.0 : 65536.0;
        if (a == 2 && !(nmag[a] + nerr <= 1.0)) return 0;
        if (a < 2 && nmag[a] + nerr > 1.0) *check_vertices = 1;
        serr[a] = 1.01 * (fabs(vps[a]) * nerr +
                          TNL_ULP * (3.0 * fabs(vps[a]) * (nmag[a] + nerr) + 2.0 * limit));
        if (a == 2 && ge.depth_clip) continue;   /* the depth is clamped, not tested */
        if (!(s0[a] - serr[a] >= 0.5 && s1[a] + serr[a] <= limit - 0.5)) return 0;
        if (a == 2) {
            /* Eight float24 steps of up to 2^-15 each, with room for their products. */
            double margin = serr[a] + 0x1p-11 * (fabs(vzs) * (nmag[a] + nerr) + fabs(vzc));
            if (s0[a] < margin || s1[a] + margin >= limit) *check_vertices = 1;
        }
    }
    /* A pixel beyond the corners, or more where the rounding needs it: its bound, and an eighth
     * for the backend's snap to 1/16 pixel and the box's own conversion to float. */
    const double mx = fmax(1.0, serr[0] + 0.125), my = fmax(1.0, serr[1] + 0.125);
    box[0] = (float)(s0[0] - offx - mx); box[1] = (float)(s0[1] - offy - my);
    box[2] = (float)(s1[0] - offx + mx); box[3] = (float)(s1[1] - offy + my);
    return 1;
}

static int tnl_grow(void **buf, uint32_t *cap, uint32_t need, size_t elem) {
    if (need <= *cap) return 1;
    uint32_t n = *cap ? *cap : 1024u;
    while (n < need) n *= 2u;
    void *p = realloc(*buf, (size_t)n * elem);
    if (!p) return 0;
    *buf = p;
    *cap = n;
    return 1;
}

/* The parameter record: every value ge.c's T&L reads for this PRIM, derived exactly as
 * transform_model_vtx_clip and light_vertex derive it. */
static void tnl_params(const VFmt *vf, GeTnlParams *p) {
    memset(p, 0, sizeof(*p));
    memcpy(p->world, ge.world, sizeof(p->world));
    memcpy(p->view, ge.view, sizeof(p->view));
    memcpy(p->proj, ge.proj, sizeof(p->proj));
    memcpy(p->bone, ge.bone, sizeof(p->bone));
    for (int i = 0; i < 6; i++) p->vp[i] = decode_float24(ge.viewport_raw[i]);
    p->off[0] = (float)(ge.offsetx & 0xFFFF) / 16.0f;
    p->off[1] = (float)(ge.offsety & 0xFFFF) / 16.0f;
    p->tex[0] = ge.tex_scale_u; p->tex[1] = ge.tex_scale_v;
    p->tex[2] = ge.tex_off_u;   p->tex[3] = ge.tex_off_v;
    p->tex[4] = (float)ge.tex_w; p->tex[5] = (float)ge.tex_h;
    if (ge.fog_enable && !ge_env_nofog()) {
        float fend = 0.0f, fslope = 0.0f, fconst = 1.0f;
        if (ge_fog_coeffs(&fend, &fslope, &fconst) == 1) {
            p->fog_mode = 1;
            p->fog[2] = fconst;
        } else {
            p->fog_mode = 2;
            p->fog[0] = fend;
            p->fog[1] = fslope;
        }
    }
    p->weights = (uint32_t)vf->w_n;
    p->whole_depth = (uint32_t)g_ge_whole_depth;
    if (ge.lighting_enable && !ge_env_nolight()) {
        const LightConsts *lc = light_consts();
        p->lighting = 1;
        p->mat_update = lc->mat_update;
        int maa = ge.material_alpha_set ? ge.material_alpha : 255;
        p->lit_alpha = (uint32_t)clamp8((maa * ge.amb_alpha + 127) / 255);
        p->amb_alpha = (uint32_t)ge.amb_alpha;
        for (int ch = 0; ch < 3; ch++) {
            p->mat_amb[ch] = lc->mat_amb[ch];
            p->mat_dif[ch] = lc->mat_dif[ch];
            p->emissive[ch] = lc->emissive[ch];
            p->amb[ch] = lc->amb[ch];
            p->mat_spe[ch] = lc->mat_spe[ch];
        }
        p->spec_exp = lc->spec_exp;
        p->separate = (uint32_t)lc->separate;
        for (int i = 0; i < GE_TNL_LIGHTS; i++) {
            const LightConst *l = &lc->light[i];
            GeTnlLight *o = &p->light[i];
            o->on = (uint32_t)l->on;
            o->point = l->type != 0;
            o->l[0] = l->lx; o->l[1] = l->ly; o->l[2] = l->lz;
            for (int ch = 0; ch < 3; ch++) {
                o->acol[ch] = l->acol[ch];
                o->dcol[ch] = l->dcol[ch];
                o->att[ch] = ge.light_att[i][ch];
                o->scol[ch] = l->scol[ch];
                o->dir[ch] = l->dir[ch];
            }
            o->comp = (uint32_t)l->comp;
            o->spot = (uint32_t)l->spot;
            o->spot_exp = l->spot_exp;
            o->spot_cut = l->spot_cut;
        }
    }
}

/* Offer the PRIM to the backend. Returns 1 when the backend drew it (or, as raster_tri would
 * for every triangle, the depth surface could not be prepared), 0 to run the CPU path. */
static int ge_tnl_try_prim(int type, int count, const VFmt *vf, uint32_t vbase, uint32_t ibase,
                           int idxfmt) {
    /* Fill's wings (wide_tri) need ge.c's own screen-space triangles, and a motion tap needs
     * its clip positions. */
    if (!s_gpu || !s_gpu->tnl_prim || !ge_tnl_enabled() || count < 3 || s_wide_d || s_motion_tap) return 0;
    int why = tnl_state_why(type, vf);
    if (why >= 0) { tnl_decline(why); return 0; }
    uint32_t ntri = (uint32_t)ge_time_prim_count(type, count);
    if (!tnl_grow((void **)&s_tnl_refs, &s_tnl_refs_cap, (uint32_t)count, sizeof(GeTnlVtx)) ||
        !tnl_grow((void **)&s_tnl_tri, &s_tnl_tri_cap, ntri * 3u, sizeof(uint32_t))) {
        tnl_decline(GE_TNL_WHY_ALLOC);
        return 0;
    }
    /* Decode every reference once (with morphing, without skinning) and bound the positions. */
    double lo[3] = { HUGE_VAL, HUGE_VAL, HUGE_VAL }, hi[3] = { -HUGE_VAL, -HUGE_VAL, -HUGE_VAL };
    double wlo[GE_TNL_MAX_WEIGHTS], whi[GE_TNL_MAX_WEIGHTS];
    for (int i = 0; i < GE_TNL_MAX_WEIGHTS; i++) { wlo[i] = HUGE_VAL; whi[i] = -HUGE_VAL; }
    int lit = ge.lighting_enable && !ge_env_nolight();
    for (int i = 0; i < count; i++) {
        uint32_t a = prim_vtx_addr(vbase, ibase, idxfmt, i, vf->stride);
        GeTnlVtx *o = &s_tnl_refs[i];
        memset(o, 0, sizeof(*o));
        read_packed_vertex(a, vf, &o->x, &o->y, &o->z, &o->nx, &o->ny, &o->nz, &o->u, &o->v,
                           &o->rgba, o->w);
        float pos[3] = { o->x, o->y, o->z }, nrm[3] = { o->nx, o->ny, o->nz };
        if (!tnl_nums_ok(pos, 3) || (lit && !tnl_nums_ok(nrm, 3)) || !tnl_nums_ok(o->w, vf->w_n)) {
            tnl_decline(GE_TNL_WHY_VERTEX_RANGE);
            return 0;
        }
        if (ge.tex_enable && (!tnl_num_ok(o->u) || !tnl_num_ok(o->v))) {
            tnl_decline(GE_TNL_WHY_TEXCOORD_RANGE);
            return 0;
        }
        for (int k = 0; k < 3; k++) {
            if (pos[k] < lo[k]) lo[k] = pos[k];
            if (pos[k] > hi[k]) hi[k] = pos[k];
        }
        for (int k = 0; k < vf->w_n; k++) {
            if (o->w[k] < wlo[k]) wlo[k] = o->w[k];
            if (o->w[k] > whi[k]) whi[k] = o->w[k];
        }
    }
    double perr[3] = { 0, 0, 0 };   /* a decoded position is exact */
    if (vf->w_n) {
        /* Skinned position = sum over bones of w_i * (B_i p): bound each B_i p over the box,
         * scale by the weight's range, and add. Its float error: each B_i p's own, and one
         * rounding for the weight's product and each sum the term is in. */
        const double pmag[3] = { fmax(fabs(lo[0]), fabs(hi[0])), fmax(fabs(lo[1]), fabs(hi[1])),
                                 fmax(fabs(lo[2]), fabs(hi[2])) };
        const double exact[3] = { 0, 0, 0 };
        double slo[3] = { 0, 0, 0 }, shi[3] = { 0, 0, 0 };
        for (int b = 0; b < vf->w_n; b++) {
            const float *m = ge.bone + 12 * b;
            for (int ax = 0; ax < 3; ax++) {
                double c = m[9 + ax], e = 0.0;
                for (int k = 0; k < 3; k++) {
                    double mid = 0.5 * (lo[k] + hi[k]), half = 0.5 * (hi[k] - lo[k]);
                    c += (double)m[3 * k + ax] * mid;
                    e += fabs((double)m[3 * k + ax]) * half;
                }
                double blo = c - e, bhi = c + e;
                double p0 = wlo[b] * blo, p1 = wlo[b] * bhi, p2 = whi[b] * blo, p3 = whi[b] * bhi;
                slo[ax] += fmin(fmin(p0, p1), fmin(p2, p3));
                shi[ax] += fmax(fmax(p0, p1), fmax(p2, p3));
                const double bmag = fmax(fabs(blo), fabs(bhi)), wt = fmax(fabs(wlo[b]), fabs(whi[b]));
                perr[ax] += 1.01 * wt * (tnl_row_err(m + ax, 3, pmag, exact, bmag) +
                                         (vf->w_n + 1) * TNL_ULP * bmag);
            }
        }
        memcpy(lo, slo, sizeof(lo));
        memcpy(hi, shi, sizeof(hi));
    }
    float box[4];
    int check_vertices = 0;
    if (!tnl_corners_ok(lo, hi, perr, box, &check_vertices)) { tnl_decline(GE_TNL_WHY_CLIP); return 0; }
    /* Large translations can put the bound outside a plane even when every
     * vertex is inside. Leave any actual crossing to ge.c's primitive tests. */
    if (check_vertices) {
        for (int i = 0; i < count; i++) {
            CVtx v;
            transform_vtx_clip(prim_vtx_addr(vbase, ibase, idxfmt, i, vf->stride), vf, &v);
            if (v.nf || v.oor || outside_xy(&v)) { tnl_decline(GE_TNL_WHY_CLIP); return 0; }
        }
    }
    /* The triangles, in the order draw_prim submits them. */
    uint32_t n = 0;
    for (int i = 2; i < count; i++) {
        int i0, i1, i2;
        if      (type == 3) { if (i % 3 != 2) continue; i0 = i - 2; i1 = i - 1; i2 = i; }
        else if (type == 4) { i0 = i - 2; i1 = i - 1; i2 = i; }
        else                { i0 = 0;     i1 = i - 1; i2 = i; }
        if (ge.cull_enable) {
            int flip = ((ge.cull & 1) == 0) ^ ((type == 4) ? (i & 1) : 0);
            if (flip) { int t = i0; i0 = i1; i1 = t; }
        }
        s_tnl_tri[n++] = (uint32_t)i0;
        s_tnl_tri[n++] = (uint32_t)i1;
        s_tnl_tri[n++] = (uint32_t)i2;
    }
    /* raster_tri prepares the depth surface before every triangle it hands the backend. */
    if (ge.ztest_enable && !ge_zbuf_prepare_current()) return 1;
    GeTnlParams params;
    tnl_params(vf, &params);
    GeTnlPrim prim = { &params, s_tnl_refs, (uint32_t)count, s_tnl_tri, n / 3u,
                       { box[0], box[1], box[2], box[3] } };
    uint64_t profile_started = ge_cpu_profile_begin();
    int taken = s_gpu->tnl_prim(&prim);
    ge_cpu_profile_end(GE_CPU_GPU_HOOK, profile_started);
    if (!taken) { tnl_decline(GE_TNL_WHY_BACKEND); return 0; }
    s_tnl_taken++;
    s_tnl_window.taken++;
    s_stat.gpuprim += n / 3u;
    return 1;
}

/* ---- GE scene record (#1330, ge_scene.h) ----
 *
 * draw_prim hands each PRIM's record to the one registered consumer before the PRIM is drawn.
 * The pointer starts at ge_scene_probe, which reads SR_GESCENE once, at the first PRIM, patch or
 * VAP, and either registers the dump or clears the pointer, so a run without SR_GESCENE pays one
 * predicted branch for each of these commands from then on. */
static void ge_scene_probe(const GeSceneRecord *rec, void *user);
static GeSceneConsumer s_scene_fn = ge_scene_probe;
static void *s_scene_user;

static void ge_scene_dump_end(int frame_over);

void ge_scene_set_consumer(GeSceneConsumer fn, void *user) {
    ge_scene_dump_end(0);
    s_scene_fn = fn;
    s_scene_user = user;
}

const char *ge_thread_refusal(void) {
    ge_capture_configure();
    ge_transition_trace_configure();
    if (g_ge_capture_active || (s_capture_path && !s_capture_done)) return "a GE capture";
    if (s_draw_observer) return "a draw observer";
    if (s_tr_enabled > 0) return "the transition trace";
    if (s_scene_fn && s_scene_fn != ge_scene_probe) return "a scene consumer";
    if (s_motion_tap) return "a motion tap";
    if (sr_ge_texture_sample_hook) return "the movie texture measurement";
    return NULL;
}

/* Where vertex `i` of a recorded draw lies, with the record's vertex format: 0 when its index
 * list or the vertex itself is outside guest memory. ge_scene_vertex and
 * ge_scene_project_for_test resolve indices the same way through it. */
static int ge_scene_vertex_addr(const GeSceneRecord *rec, uint32_t i, VFmt *vf, uint32_t *addr) {
    decode_vtype(rec->vtype, vf);
    if (rec->index_format && !sr_inrange_n(rec->index_addr, rec->index_bytes)) return 0;
    uint32_t a = rec->vertex_addr +
                 (rec->index_format ? index_value(rec->index_addr, (int)rec->index_format, (int)i) : i) *
                 (uint32_t)vf->stride;
    if (!sr_inrange_n(a, (uint32_t)vf->stride)) return 0;
    *addr = a;
    return 1;
}

int ge_scene_vertex(const GeSceneRecord *rec, uint32_t i, GeSceneVertex *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!rec || rec->version != GE_SCENE_RECORD_VERSION || i >= rec->count) return 0;
    VFmt vf;
    uint32_t a;
    if (!ge_scene_vertex_addr(rec, i, &vf, &a)) return 0;
    read_packed_vertex(a, &vf, &out->pos[0], &out->pos[1], &out->pos[2],
                       &out->nrm[0], &out->nrm[1], &out->nrm[2], &out->uv[0], &out->uv[1],
                       &out->rgba, out->weight);
    return 1;
}

int ge_scene_project_for_test(const GeSceneRecord *rec, uint32_t i, GeVtx *out) {
    if (!out || !rec || rec->version != GE_SCENE_RECORD_VERSION || rec->through || i >= rec->count)
        return 0;
    VFmt vf;
    uint32_t a;
    if (!ge_scene_vertex_addr(rec, i, &vf, &a)) return 0;
    ModelVtx m;
    CVtx c;
    decode_model_vtx(a, &vf, &m);
    transform_model_vtx_clip(&m, &c);
    if (c.nf || !(c.cw > NEAR_W)) return 0;
    project_corner_cvtx(&c, out);
    return 1;
}

void ge_scene_draw(const GeSceneRecord *rec, GeSceneDraw *out) {
    const GeState *g = rec->ge;
    GeSceneCamera *c = &out->camera;
    /* Cameras are compared by their bytes. Adding 0 turns a -0 into 0. */
    for (int i = 0; i < 12; i++) c->view[i] = g->view[i] + 0.0f;
    for (int i = 0; i < 16; i++) c->proj[i] = g->proj[i] + 0.0f;
    memcpy(c->viewport, g->viewport_raw, sizeof c->viewport);
    c->offsetx = g->offsetx;
    c->offsety = g->offsety;
    out->fbp = ge_fb_addr_of(g);
    out->triangles = rec->triangles;
    /* Flat: through mode, a clear, or a projection with constant clip w. Hints, not GE state. */
    out->flat = rec->through || g->clear || (!g->proj[3] && !g->proj[7] && !g->proj[11]);
    /* No depth tested and none written: no test, which writes none either, or ALWAYS with writes off. */
    out->background = !g->ztest_enable || ((g->ztest & 7) == 1 && g->zwrite_disable);
    out->stencil_ref = (uint8_t)(g->stencil_test >> 8);
    out->stencil_mask = (uint8_t)(g->stencil_test >> 16);
    /* The target stores no, one, four or eight stencil bits. Keep the original reference too. */
    int fmt = g->fbfmt & 3;
    int stencil = g->stencil_enable && fmt;
    out->stored_ref = fmt == 1 ? (out->stencil_ref >> 7) * 255 :
                      fmt == 2 ? (out->stencil_ref >> 4) * 17 : out->stencil_ref;
    int bits = fmt == 1 ? 0x80 : fmt == 2 ? 0xF0 : 0xFF;     /* the mask's bits that reach them */
    int fail = g->stencil_op & 7, depth_fail = (g->stencil_op >> 8) & 7, pass = (g->stencil_op >> 16) & 7;
    out->writes_ref = stencil && (g->stencil_test & 7) && pass == 2 && !(g->mask_alpha & bits);  /* REPLACE */
    /* EQUAL, and the draw can write neither stencil nor depth: the stencil is masked, or every
     * operation the draw can reach is KEEP. */
    int keeps = (g->mask_alpha & bits) == bits || (!fail && !pass && (out->background || !depth_fail));
    out->tests_ref = stencil && (g->stencil_test & 7) == 2 && out->stencil_mask && keeps &&
                     (out->background || g->zwrite_disable);
    out->kind = GE_SCENE_UNKNOWN;
    out->has_object = 0;
}

GeSceneStatus ge_scene_classify(GeSceneDraw *draws, size_t count, uint32_t display_fbp) {
    const GeSceneCamera *camera[GE_SCENE_MAX_CAMERAS];
    uint64_t votes[GE_SCENE_MAX_CAMERAS] = { 0 };
    unsigned used = 0, best = 0;
    int overflow = 0;
    display_fbp = ge_target_addr(display_fbp);
    for (size_t i = 0; i < count; i++) {
        GeSceneDraw *d = &draws[i];
        d->kind = GE_SCENE_UNKNOWN;
        d->has_object = 0;
        if (overflow || d->fbp != display_fbp || d->flat || d->background || d->tests_ref ||
            !d->triangles) continue;
        unsigned j = 0;
        while (j < used && memcmp(camera[j], &d->camera, sizeof d->camera)) j++;
        if (j == GE_SCENE_MAX_CAMERAS) {
            overflow = 1;
            continue;
        }
        if (j == used) camera[used++] = &d->camera;
        votes[j] += d->triangles;
    }
    if (overflow) return GE_SCENE_CAMERA_LIMIT;
    for (unsigned j = 1; j < used; j++)
        if (votes[j] > votes[best]) best = j;

    uint8_t refs[256] = { 0 };
    int world = 0;
    for (size_t i = 0; i < count; i++) {
        GeSceneDraw *d = &draws[i];
        if (d->fbp != display_fbp) d->kind = GE_SCENE_HELPER;
        else if (d->flat) d->kind = GE_SCENE_UI;
        else if (!used || memcmp(camera[best], &d->camera, sizeof d->camera)) d->kind = GE_SCENE_HELPER;
        else if (d->tests_ref && world) {
            d->kind = GE_SCENE_STICKER;
            for (unsigned r = 0; r < 256; r++)
                if (refs[r] && !((r ^ d->stencil_ref) & d->stencil_mask)) d->has_object = 1;
        } else if (d->background && !world) d->kind = GE_SCENE_SKY;
        else {
            d->kind = GE_SCENE_WORLD;
            if (d->triangles && !d->tests_ref) world = 1;   /* only a draw that voted starts the scene */
            if (d->writes_ref) refs[d->stored_ref] = 1;
        }
    }
    return used ? GE_SCENE_OK : GE_SCENE_NO_CAMERA;
}

static void ge_scene_emit(int type, int count, uint32_t triangles, const VFmt *vf, int idxfmt, uint32_t vbase,
                          uint32_t ibase, unsigned long prim_index, uint32_t list_addr,
                          uint32_t cmd_addr) {
    GeSceneRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.version = GE_SCENE_RECORD_VERSION;
    rec.size = (uint32_t)sizeof(rec);
    rec.frame = s_ge_frame;
    rec.list_addr = list_addr;
    rec.cmd_addr = cmd_addr;
    rec.prim_index = (uint64_t)prim_index;
    rec.type = (uint32_t)type;
    rec.triangles = triangles;
    rec.count = (uint32_t)count;
    rec.vtype = ge.vtype;
    rec.through = (uint32_t)vf->through;
    rec.weights = (uint32_t)vf->w_n;
    rec.morphs = (uint32_t)vf->morph_n;
    rec.index_format = (uint32_t)idxfmt;
    rec.vertex_addr = vbase;
    rec.vertex_stride = (uint32_t)vf->stride;
    rec.vertex_span = (uint32_t)count;
    if (idxfmt) {
        rec.index_addr = ibase;
        rec.index_bytes = (uint32_t)count << (idxfmt - 1);
        uint32_t span = 0;
        if (sr_inrange_n(ibase, rec.index_bytes)) {
            for (int i = 0; i < count; i++) {
                uint32_t v = index_value(ibase, idxfmt, i);
                if (v >= span) span = v + 1u;
            }
        }
        rec.vertex_span = span;
    }
    rec.ge = &ge;
    s_scene_fn(&rec, s_scene_user);
}

/* SR_GESCENE: the one-frame dump (ge_scene.h has the format). */
static FILE *s_scene_dump_file;
static uint32_t s_scene_dump_frame;
static GeSceneDumpCounts s_scene_dump_records;
static char s_scene_dump_path[1024];
static int s_scene_dump_state = GE_SCENE_DUMP_IDLE;
static int s_scene_dump_exit_hooked;
static void ge_scene_dump_consumer(const GeSceneRecord *rec, void *user);
static void ge_scene_dump_end_state(int frame_over);

/* A write failed: the file is closed and nothing more is written or claimed. */
static void ge_scene_dump_fail(const char *why) {
    fprintf(stderr, "GESCENE WRITE_FAIL (%s %s)\n", why, s_scene_dump_path);
    if (s_scene_dump_file) fclose(s_scene_dump_file);
    s_scene_dump_file = NULL;
    s_scene_dump_state = GE_SCENE_DUMP_WRITE_FAIL;
    if (s_scene_fn == ge_scene_dump_consumer) s_scene_fn = NULL;
}

/* Ends the dump. frame_over: a later GE frame began, so the file holds the whole frame. Otherwise
 * the run ended, or the consumer was replaced, before that: the frame is NOT_CAPTURED, and a file
 * already started keeps the records written so far. */
static void ge_scene_dump_end(int frame_over) {
    ge_scene_dump_end_state(frame_over);
    if (s_scene_fn == ge_scene_dump_consumer && s_scene_dump_state != GE_SCENE_DUMP_WAITING &&
        s_scene_dump_state != GE_SCENE_DUMP_WRITING)
        s_scene_fn = NULL;
}

static void ge_scene_dump_end_state(int frame_over) {
    char counts[144];
    if (s_scene_dump_state != GE_SCENE_DUMP_WRITING && s_scene_dump_state != GE_SCENE_DUMP_WAITING)
        return;
    snprintf(counts, sizeof counts, "omitted: %" PRIu64 " Bezier, %" PRIu64 " spline, %" PRIu64 " immediate vertices",
             s_scene_dump_records.bezier, s_scene_dump_records.spline, s_scene_dump_records.immediate);
    if (s_scene_dump_state == GE_SCENE_DUMP_WRITING) {
        FILE *f = s_scene_dump_file;
        s_scene_dump_file = NULL;
        if (fclose(f) != 0) {
            fprintf(stderr, "GESCENE WRITE_FAIL (cannot close %s)\n", s_scene_dump_path);
            s_scene_dump_state = GE_SCENE_DUMP_WRITE_FAIL;
        } else if (frame_over) {
            s_scene_dump_state = GE_SCENE_DUMP_DONE;
            fprintf(stderr, "GESCENE: frame %" PRIu32 ": %" PRIu64 " records -> %s (%s)\n", s_scene_dump_frame,
                    s_scene_dump_records.prim, s_scene_dump_path, counts);
        } else {
            s_scene_dump_state = GE_SCENE_DUMP_NOT_CAPTURED;
            fprintf(stderr,
                    "GESCENE NOT_CAPTURED (GE frame %" PRIu32 " had not ended; its first %" PRIu64 " records are in %s) (%s)\n",
                    s_scene_dump_frame, s_scene_dump_records.prim, s_scene_dump_path, counts);
        }
    } else if (s_scene_dump_state == GE_SCENE_DUMP_WAITING) {
        s_scene_dump_state = GE_SCENE_DUMP_NOT_CAPTURED;
        fprintf(stderr, "GESCENE NOT_CAPTURED (GE frame %" PRIu32 " drew no PRIM before the dump ended) (%s)\n",
                s_scene_dump_frame, counts);
    }
}

void ge_scene_dump_finish(void) { ge_scene_dump_end(0); }

/* ge_set_frame, before the frame number changes: a dump of an earlier frame is complete. */
static void ge_scene_frame_begins(uint32_t frame) {
    if ((s_scene_dump_state == GE_SCENE_DUMP_WRITING || s_scene_dump_state == GE_SCENE_DUMP_WAITING) &&
        frame > s_scene_dump_frame)
        ge_scene_dump_end(s_scene_dump_state == GE_SCENE_DUMP_WRITING);
}

GeSceneDumpCounts ge_scene_dump_counts_for_test(void) { return s_scene_dump_records; }
int ge_scene_dump_state_for_test(void) { return s_scene_dump_state; }
void ge_scene_dump_end_for_test(void) { ge_scene_dump_end(0); }
void ge_scene_dump_rearm_for_test(void) {
    ge_scene_dump_end(0);
    s_scene_dump_state = GE_SCENE_DUMP_IDLE;
    s_scene_dump_records = (GeSceneDumpCounts){ 0 };
    s_scene_dump_path[0] = '\0';
    s_scene_fn = ge_scene_probe;
    s_scene_user = NULL;
}

/* The record's bytes, appended to a growing buffer; 0 when the buffer could not grow. */
typedef struct { uint8_t *p; size_t n, cap; int ok; } GeSceneBuf;

static void gsb_put(GeSceneBuf *b, const void *src, size_t n) {
    if (!b->ok) return;
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2u : 4096u;
        while (cap < b->n + n) cap *= 2u;
        uint8_t *p = (uint8_t *)realloc(b->p, cap);
        if (!p) { b->ok = 0; return; }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, src, n);
    b->n += n;
}
/* The host is little-endian on every supported target (recomp.h's guest access relies on it). */
static void gsb_u32(GeSceneBuf *b, uint32_t v) { gsb_put(b, &v, 4); }
static void gsb_i32(GeSceneBuf *b, int v) { int32_t s = (int32_t)v; gsb_put(b, &s, 4); }
static void gsb_f32s(GeSceneBuf *b, const float *f, size_t n) { gsb_put(b, f, n * 4u); }
static void gsb_u32s(GeSceneBuf *b, const uint32_t *v, size_t n) { gsb_put(b, v, n * 4u); }

static void ge_scene_dump_consumer(const GeSceneRecord *rec, void *user) {
    (void)user;
    if (s_scene_dump_state != GE_SCENE_DUMP_WAITING && s_scene_dump_state != GE_SCENE_DUMP_WRITING)
        return;
    if (rec->frame != s_scene_dump_frame) {
        if (rec->frame > s_scene_dump_frame)
            ge_scene_dump_end(s_scene_dump_state == GE_SCENE_DUMP_WRITING);
        return;
    }
    if (s_scene_dump_state == GE_SCENE_DUMP_WAITING) {
        s_scene_dump_file = fopen(s_scene_dump_path, "wb");
        if (!s_scene_dump_file) {
            ge_scene_dump_fail("cannot create");
            return;
        }
        s_scene_dump_state = GE_SCENE_DUMP_WRITING;
        uint32_t head[2] = { 1u, s_scene_dump_frame };
        if (fwrite("NKGESCN1", 1, 8, s_scene_dump_file) != 8 ||
            fwrite(head, 4, 2, s_scene_dump_file) != 2) {
            ge_scene_dump_fail("short write to");
            return;
        }
    }
    const GeState *g = rec->ge;
    GeSceneBuf b = { NULL, 0, 0, 1 };
    gsb_u32(&b, 0x4D495250u);
    gsb_u32(&b, 0u);                         /* record_bytes, patched below */
    /* identity */
    gsb_u32(&b, rec->frame); gsb_u32(&b, rec->list_addr); gsb_u32(&b, rec->cmd_addr);
    gsb_put(&b, &rec->prim_index, 8);
    gsb_u32(&b, rec->type); gsb_u32(&b, rec->count); gsb_u32(&b, rec->vtype);
    gsb_u32(&b, rec->through); gsb_u32(&b, rec->weights); gsb_u32(&b, rec->morphs);
    gsb_u32(&b, rec->index_format); gsb_u32(&b, rec->vertex_addr); gsb_u32(&b, rec->vertex_stride);
    gsb_u32(&b, rec->vertex_span); gsb_u32(&b, rec->index_addr); gsb_u32(&b, rec->index_bytes);
    /* transforms */
    gsb_f32s(&b, g->world, 12); gsb_f32s(&b, g->view, 12); gsb_f32s(&b, g->proj, 16);
    gsb_f32s(&b, g->bone, 96); gsb_f32s(&b, g->tgen, 12);
    gsb_u32s(&b, g->viewport_raw, 6); gsb_u32(&b, g->offsetx); gsb_u32(&b, g->offsety);
    gsb_i32(&b, g->scis_x1); gsb_i32(&b, g->scis_y1); gsb_i32(&b, g->scis_x2); gsb_i32(&b, g->scis_y2);
    gsb_u32(&b, g->minz); gsb_u32(&b, g->maxz);
    /* targets */
    gsb_u32(&b, g->fbp); gsb_u32(&b, g->fbw); gsb_u32(&b, g->fbfmt); gsb_u32(&b, g->zbp); gsb_u32(&b, g->zbw);
    /* texture */
    gsb_u32(&b, (uint32_t)g->tex_enable); gsb_u32(&b, g->tex_addr); gsb_u32(&b, g->tex_bufw);
    gsb_u32(&b, g->tex_fmt); gsb_u32(&b, (uint32_t)g->tex_w); gsb_u32(&b, (uint32_t)g->tex_h);
    gsb_u32(&b, (uint32_t)g->tex_swizzle); gsb_u32(&b, g->tex_wrap); gsb_u32(&b, g->tex_func);
    gsb_u32(&b, g->tex_env); gsb_u32(&b, g->tex_filter); gsb_u32(&b, g->tex_map_mode);
    gsb_u32(&b, g->tex_shade_ls); gsb_u32(&b, g->clut_addr); gsb_u32(&b, g->clut_fmt);
    gsb_u32(&b, g->clut_gen);
    gsb_f32s(&b, &g->tex_scale_u, 1); gsb_f32s(&b, &g->tex_scale_v, 1);
    gsb_f32s(&b, &g->tex_off_u, 1); gsb_f32s(&b, &g->tex_off_v, 1);
    /* output */
    gsb_u32(&b, (uint32_t)g->blend_enable); gsb_u32(&b, g->blend_mode); gsb_u32(&b, g->blend_fixa);
    gsb_u32(&b, g->blend_fixb); gsb_u32(&b, (uint32_t)g->atest_enable); gsb_u32(&b, g->atest);
    gsb_u32(&b, (uint32_t)g->ztest_enable); gsb_u32(&b, g->ztest); gsb_u32(&b, (uint32_t)g->zwrite_disable);
    gsb_u32(&b, g->depth_clip); gsb_u32(&b, (uint32_t)g->fog_enable);
    gsb_f32s(&b, &g->fog_end, 1); gsb_f32s(&b, &g->fog_slope, 1); gsb_u32(&b, g->fog_color);
    gsb_u32(&b, (uint32_t)g->dither_enable); gsb_u32(&b, (uint32_t)g->cull_enable); gsb_u32(&b, g->cull);
    gsb_u32(&b, (uint32_t)g->clear); gsb_u32(&b, g->clear_mode); gsb_u32(&b, (uint32_t)g->shade_gouraud);
    gsb_u32(&b, (uint32_t)g->stencil_enable); gsb_u32(&b, (uint32_t)g->color_test_enable);
    gsb_u32(&b, (uint32_t)g->logic_op_enable); gsb_u32(&b, g->mask_rgb); gsb_u32(&b, (uint32_t)g->mask_alpha);
    /* lighting */
    gsb_u32(&b, (uint32_t)g->lighting_enable); gsb_u32(&b, (uint32_t)g->light_mode);
    gsb_u32(&b, (uint32_t)g->reverse_normal);
    for (int i = 0; i < 4; i++) gsb_u32(&b, (uint32_t)g->light_on[i]);
    gsb_u32s(&b, g->light_type, 4);
    gsb_f32s(&b, &g->light_pos[0][0], 12); gsb_f32s(&b, &g->light_dir[0][0], 12);
    gsb_f32s(&b, &g->light_att[0][0], 12); gsb_f32s(&b, g->light_spot_exp, 4);
    gsb_f32s(&b, g->light_spot_cut, 4);
    gsb_u32s(&b, g->light_acol, 4); gsb_u32s(&b, g->light_dcol, 4); gsb_u32s(&b, g->light_scol, 4);
    gsb_u32(&b, g->amb_color); gsb_u32(&b, (uint32_t)g->amb_alpha); gsb_u32(&b, g->material);
    gsb_u32(&b, g->mat_emissive); gsb_u32(&b, g->mat_diffuse); gsb_u32(&b, g->mat_specular);
    gsb_u32(&b, g->mat_update);
    gsb_f32s(&b, &g->spec_coef, 1); gsb_f32s(&b, g->morph_weight, 8);
    /* vertices */
    gsb_u32(&b, rec->count);
    for (uint32_t i = 0; i < rec->count; i++) {
        GeSceneVertex v;
        ge_scene_vertex(rec, i, &v);       /* zeros when refused */
        gsb_f32s(&b, v.pos, 3); gsb_f32s(&b, v.nrm, 3); gsb_f32s(&b, v.uv, 2);
        gsb_u32(&b, v.rgba); gsb_f32s(&b, v.weight, GE_SCENE_MAX_WEIGHTS);
    }
    /* Append after the v1 vertices. */
    gsb_u32(&b, g->stencil_test); gsb_u32(&b, g->stencil_op);
    gsb_u32(&b, g->color_test); gsb_u32(&b, g->color_ref); gsb_u32(&b, g->color_test_mask);
    gsb_u32(&b, g->logic_op); gsb_u32(&b, rec->triangles);
    if (!b.ok || b.n > UINT32_MAX) {
        free(b.p);
        ge_scene_dump_fail("out of memory for a record of");
        return;
    }
    uint32_t bytes = (uint32_t)b.n;
    memcpy(b.p + 4, &bytes, 4);
    if (fwrite(b.p, 1, b.n, s_scene_dump_file) != b.n || fflush(s_scene_dump_file) != 0) {
        free(b.p);
        ge_scene_dump_fail("short write to");
        return;
    }
    free(b.p);
    s_scene_dump_records.prim++;
}

static void ge_scene_probe(const GeSceneRecord *rec, void *user) {
    (void)user;
    s_scene_fn = NULL;
    const char *frame = getenv("SR_GESCENE");
    if (!frame || !*frame) return;
    char *end = NULL;
    /* strtoull accepts a sign and spaces and wraps "-1", so only digits are a frame number; a
     * value past 64 bits saturates and is refused with the rest above UINT32_MAX. */
    unsigned long long n = (*frame >= '0' && *frame <= '9') ? strtoull(frame, &end, 10) : 0u;
    if (!end || *end || n > UINT32_MAX) {
        s_scene_dump_state = GE_SCENE_DUMP_CONFIG_FAIL;
        fprintf(stderr, "GESCENE CONFIG_FAIL (SR_GESCENE must be one GE frame number)\n");
        return;
    }
    const char *dir = getenv("SR_GESCENE_DIR");
    if (!dir || !*dir) {
        s_scene_dump_state = GE_SCENE_DUMP_CONFIG_FAIL;
        fprintf(stderr, "GESCENE CONFIG_FAIL (SR_GESCENE_DIR must name an existing output directory)\n");
        return;
    }
    int len = snprintf(s_scene_dump_path, sizeof(s_scene_dump_path), "%s/gescene_f%" PRIu32 ".bin",
                       dir, (uint32_t)n);
    if (len < 0 || (size_t)len >= sizeof(s_scene_dump_path)) {
        s_scene_dump_state = GE_SCENE_DUMP_CONFIG_FAIL;
        fprintf(stderr, "GESCENE CONFIG_FAIL (SR_GESCENE_DIR is too long)\n");
        return;
    }
    s_scene_dump_frame = (uint32_t)n;
    s_scene_dump_state = GE_SCENE_DUMP_WAITING;
    if (!s_scene_dump_exit_hooked) {
        if (atexit(ge_scene_dump_finish) != 0) {
            s_scene_dump_state = GE_SCENE_DUMP_CONFIG_FAIL;
            fprintf(stderr, "GESCENE CONFIG_FAIL (cannot register the end-of-run report)\n");
            return;
        }
        s_scene_dump_exit_hooked = 1;
    }
    s_scene_fn = ge_scene_dump_consumer;
    if (rec) ge_scene_dump_consumer(rec, NULL);
}

/* A frame may start or end without a PRIM. Only VAP submits an immediate vertex. */
static void ge_scene_omit(uint32_t cmd) {
    if (s_scene_fn == ge_scene_probe) ge_scene_probe(NULL, NULL);
    if (s_scene_fn != ge_scene_dump_consumer || s_ge_frame != s_scene_dump_frame) return;
    if (cmd == GE_BEZIER) s_scene_dump_records.bezier++;
    else if (cmd == GE_SPLINE) s_scene_dump_records.spline++;
    else s_scene_dump_records.immediate++;
}

/* When an entire 3D primitive lands behind the near plane (all clip-w <= NEAR_W), dump the raw
 * model-space position, the resulting w's, and the full matrix state -- distinguishes "camera
 * genuinely faces away" from "our matrix state is wrong for this draw". Budgeted per stat window
 * (reset alongside the other SR_GESTAT trace budgets). */
static void near_dump(const char *what, uint32_t a0, const VFmt *vf, const CVtx *cv, int n) {
    if (s_stat_on <= 0 || s_neardump >= 3) return;
    s_neardump++;
    float mx, my, mz; read_pos(a0, vf, &mx, &my, &mz);
    fprintf(stderr, "NEARDUMP f=%" PRIu32 " %s vtype=0x%06" PRIx32 " raw=(%g,%g,%g) cw=(", s_ge_frame, what, ge.vtype, mx, my, mz);
    for (int i = 0; i < n; i++) fprintf(stderr, "%s%g", i ? "," : "", cv[i].cw);
    fprintf(stderr, ")\n  world=[%g %g %g; %g %g %g; %g %g %g; %g %g %g]\n",
            ge.world[0], ge.world[1], ge.world[2], ge.world[3], ge.world[4], ge.world[5],
            ge.world[6], ge.world[7], ge.world[8], ge.world[9], ge.world[10], ge.world[11]);
    fprintf(stderr, "  view =[%g %g %g; %g %g %g; %g %g %g; %g %g %g]\n",
            ge.view[0], ge.view[1], ge.view[2], ge.view[3], ge.view[4], ge.view[5],
            ge.view[6], ge.view[7], ge.view[8], ge.view[9], ge.view[10], ge.view[11]);
    fprintf(stderr, "  proj =[%g %g %g %g; %g %g %g %g; %g %g %g %g; %g %g %g %g]\n",
            ge.proj[0], ge.proj[1], ge.proj[2], ge.proj[3], ge.proj[4], ge.proj[5],
            ge.proj[6], ge.proj[7], ge.proj[8], ge.proj[9], ge.proj[10], ge.proj[11],
            ge.proj[12], ge.proj[13], ge.proj[14], ge.proj[15]);
}

uint32_t g_frame_prims = 0;
/* Backend-independent, per-list primitive classification for bounded GE
 * provenance traces.  Count at the command frontend before either the Vulkan
 * hook or software rasterizer can accept/drop the draw. */
unsigned long g_ge_list_through_cmds = 0, g_ge_list_transform_cmds = 0;
unsigned long g_ge_list_through_vertices = 0, g_ge_list_transform_vertices = 0;
unsigned long g_ge_list_through_sprites = 0, g_ge_list_transform_sprites = 0;
static int s_strip_cache = -1;

static int strip_cache_enabled(void) {
    if (s_strip_cache < 0) {
        const char *disable = getenv("SR_GE_STRIP_CACHE_DISABLE");
        s_strip_cache = !(disable && disable[0] && strcmp(disable, "0") != 0);
    }
    return s_strip_cache;
}

/* Account the sparse population once per primitive command.  Keeping these
 * totals out of prim_vtx_addr() leaves the hot path with only the sample
 * ordinal/mask bookkeeping; the formulas mirror the existing coarse profile. */
static void primitive_profile_note_draw(int type, int count, const VFmt *vf) {
    if (!s_primitive_profile) return;
    s_cpu_profile_stats.primitive_profile_commands[type]++;
#ifdef SR_GE_FRONTEND_PROFILE
    s_cpu_profile_stats.primitive_profile_draw_setup_eligible++;
#endif

    const uint64_t submitted = ge_time_prim_count(type, count);
    const uint64_t vertex_references = ge_prim_vertex_refs(type, count);
    uint64_t uses = vertex_references;
    if (type == 4 && strip_cache_enabled() && count >= 3) {   /* the strip cache loads each vertex once */
        uses = (uint64_t)count;
        s_cpu_profile_stats.primitive_profile_strip_cache_commands++;
        s_cpu_profile_stats.primitive_profile_strip_cache_hits += vertex_references - uses;
    }
    s_cpu_profile_stats.primitive_profile_submitted[type] += submitted;
    if (type < 3 || type == 6)
        s_cpu_profile_stats.primitive_profile_non_triangle_primitives += submitted;

    s_cpu_profile_stats.primitive_profile_vertex_references += vertex_references;
    if (type == 3 || type == 4 || type == 5)
        s_cpu_profile_stats.primitive_profile_triangle_vertex_references += vertex_references;
    else
        s_cpu_profile_stats.primitive_profile_non_triangle_vertex_references += vertex_references;

    s_cpu_profile_stats.primitive_profile_vertices += uses;
    s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE] += uses;
    if (vf->through) {
        s_cpu_profile_stats.primitive_profile_through_vertex_uses += uses;
    } else {
        s_cpu_profile_stats.primitive_profile_transform_vertices += uses;
        s_cpu_profile_stats.primitive_profile_transform_vertex_uses += uses;
        s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_TRANSFORM] += uses;
        if (ge.lighting_enable)
            s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING] += uses;
    }

    const uint64_t triangles = (type == 3 || type == 4 || type == 5) ? submitted : 0u;
    if (type == 3 || type == 4 || type == 5)
        s_cpu_profile_stats.primitive_profile_triangle_vertex_uses += uses;
    else
        s_cpu_profile_stats.primitive_profile_non_triangle_vertex_uses += uses;
    s_cpu_profile_stats.primitive_profile_triangle_candidates += triangles;
    if (vf->through)
        s_cpu_profile_stats.primitive_profile_through_triangle_candidates += triangles;
    else
        s_cpu_profile_stats.primitive_profile_transform_triangle_candidates += triangles;
    s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_ASSEMBLY] += triangles;
    if (!vf->through)
        s_cpu_profile_stats.primitive_profile_eligible[GE_PRIM_PROFILE_CLIPPING_ACCEPTANCE] += triangles;
}

/* A vertex an earlier PRIM left for one of type 7, as that PRIM transformed it (prim_keep_tail). */
typedef struct {
    CVtx clip;                     /* a through-mode vertex: w 1, inside every plane */
    Vtx screen;                    /* where it was drawn; not set when clip was behind the eye */
    float hx, hy;                  /* the drawing position times clip.cw, which any w has */
    int through;                   /* read in through mode */
} PrimKept;

/* What one PRIM command decoded to: the values every stage of draw_prim reads. */
typedef struct {
    int type, count, idxfmt;
    VFmt vf;
    uint32_t vbase, ibase;
    unsigned long prim_index;
    int watch_now;                 /* SR_GEWATCH is on and this frame is past SR_GEWATCH_AFTER */
    /* A PRIM of type 7 goes on with the primitive before it (prim_resume): `npend` vertices of that
     * one come before this command's own `count`, `total` counts both, and prim_vertex numbers them
     * all from 0. `odd` is set when a strip's vertex 0 here was an odd one of the whole strip, whose
     * triangles alternate their winding. Every other PRIM has npend 0 and odd 0. */
    int npend, total, odd;
    PrimKept pend[2];
} DrawPrimCtx;

/* What the last PRIM left for one of type 7 to go on with, as ge_imm_vertex keeps it for VAP's type 7:
 * its type, and the vertices the next primitive still needs (the open part of a line, triangle or
 * sprite, a strip's last two, a fan's first and last). PSP recording: pspautotests
 * gpu/primitives/continue (every type, in through and transform mode, with VADDR sent again and with
 * VADDR left to go on; #5672).
 *
 * Measured on a PSP-3000 (6.61, #5776). Even across lists and changes of vertex format or through
 * mode, kept vertices retain their position, lit colour, fog factor and texture coordinates.
 * Shading, fog enable and texture enable stay as the primitive began. Fog colour, texture address
 * and texture size apply to the whole new part.
 *
 * Not measured: a change of viewport scale, or a type 7 before any PRIM or in through mode after a
 * vertex with no place on the screen, which draws nothing. */
static struct {
    int type;                      /* 0 to 6, or -1 before the first PRIM */
    int n, odd;
    int flat, fog_enable, tex_enable;   /* how the primitive began */
    PrimKept v[2];
    /* The state the vertices were kept under. */
    uint32_t viewport_raw[6], offsetx, offsety;
    int tex_w, tex_h;
} s_prim_tail = { .type = -1 };

/* The two vertices a strip or fan of this PRIM would leave, as its loop transformed them. */
static struct { int n; CVtx clip[2]; Vtx vtx[2]; } s_prim_last;

static void prim_resume_note(unsigned bit, const char *what) {
    static unsigned noted;         /* each kind once per run */
    if (noted & bit) return;
    noted |= bit;
    fprintf(stderr, "GE: PRIM type 7 (go on with the last primitive): %s\n", what);
}

static float prim_kept_axis(float h, float cw, uint32_t scale, uint32_t centre, float off) {
    const float s = decode_float24(scale);
    return s != 0.0f ? (h - (decode_float24(centre) - off) * cw) / s : 0.0f;
}

/* Give a kept vertex the clip position that the viewport and offset of now put where it was drawn.
 * A triangle across the near plane is cut in clip space, and a motion tap projects from there. */
static void prim_kept_rebase(PrimKept *k) {
    const float offx = (float)(ge.offsetx & 0xFFFF) / 16.0f, offy = (float)(ge.offsety & 0xFFFF) / 16.0f;
    CVtx *c = &k->clip;
    c->cx = prim_kept_axis(k->hx, c->cw, ge.viewport_raw[0], ge.viewport_raw[3], offx);
    c->cy = prim_kept_axis(k->hy, c->cw, ge.viewport_raw[1], ge.viewport_raw[4], offy);
    if (k->through) {   /* it is never cut itself, so its depth stays between the near and far planes */
        const float z = prim_kept_axis(k->screen.z, 1.0f, ge.viewport_raw[2], ge.viewport_raw[5], 0.0f);
        c->cz = z < -1.0f ? -1.0f : z > 1.0f ? 1.0f : z;
        c->sz = k->screen.z;
    }
    if (c->cw != 0.0f) { c->sx = k->hx / c->cw + offx; c->sy = k->hy / c->cw + offy; }
}

/* Fill in a PRIM's npend, total and odd. For type 7 that also gives c->type the type it goes on with;
 * returns 0, and the command draws nothing, when there is nothing it can go on with. */
static int prim_resume(DrawPrimCtx *c) {
    c->npend = c->odd = 0;
    c->total = c->count;
    if (c->type != 7) return 1;
    if (s_prim_tail.type < 0) {
        prim_resume_note(1u, "no PRIM came before it; not drawn");
        return 0;
    }
    const int moved = memcmp(s_prim_tail.viewport_raw, ge.viewport_raw, sizeof s_prim_tail.viewport_raw) != 0 ||
                      s_prim_tail.offsetx != ge.offsetx || s_prim_tail.offsety != ge.offsety;
    const int resized = s_prim_tail.tex_w != ge.tex_w || s_prim_tail.tex_h != ge.tex_h;
    if (s_prim_tail.n && memcmp(s_prim_tail.viewport_raw, ge.viewport_raw, 3 * sizeof ge.viewport_raw[0]))
        prim_resume_note(4u, "viewport scale changed (not measured), keeping the earlier screen positions");
    for (int i = 0; i < s_prim_tail.n; i++) {
        PrimKept *k = &c->pend[i];
        *k = s_prim_tail.v[i];
        const CVtx *v = &k->clip;
        if (c->vf.through && !k->through &&
            (v->nf || v->cw <= NEAR_W || v->oor || (!ge.depth_clip && (v->ozp || v->ozn)))) {
            prim_resume_note(2u, "it goes on in through mode after a vertex with no place on the screen, which is "
                                 "not measured; not drawn");
            return 0;
        }
        if (moved || k->through) prim_kept_rebase(k);
        if (k->through) continue;
        if (resized && s_prim_tail.tex_w > 0 && s_prim_tail.tex_h > 0) {
            const float ru = (float)ge.tex_w / (float)s_prim_tail.tex_w, rv = (float)ge.tex_h / (float)s_prim_tail.tex_h;
            k->clip.u *= ru; k->screen.u *= ru;
            k->clip.v *= rv; k->screen.v *= rv;
        }
    }
    c->type = s_prim_tail.type;
    c->npend = s_prim_tail.n;
    c->total += c->npend;
    c->odd = s_prim_tail.odd;
    return 1;
}

/* A vertex of a line (types 1 and 2) or the corner of a triangle or sprite, where a PSP puts it. */
static void project_prim_cvtx(int type, const CVtx *v, Vtx *o) {
    if (type == 1 || type == 2) project_line_cvtx(v, o);
    else project_corner_cvtx(v, o);
}

static void prim_kept_from_clip(PrimKept *k, int type, const CVtx *v) {
    k->clip = *v;
    k->through = 0;
    k->hx = v->cx * decode_float24(ge.viewport_raw[0]) +
            (decode_float24(ge.viewport_raw[3]) - (float)(ge.offsetx & 0xFFFF) / 16.0f) * v->cw;
    k->hy = v->cy * decode_float24(ge.viewport_raw[1]) +
            (decode_float24(ge.viewport_raw[4]) - (float)(ge.offsety & 0xFFFF) / 16.0f) * v->cw;
    if (v->cw > NEAR_W) project_prim_cvtx(type, v, &k->screen);
}

static void prim_kept_from_vtx(PrimKept *k, const Vtx *v) {
    memset(&k->clip, 0, sizeof k->clip);
    k->clip.cw = 1.0f;
    k->clip.q = 1.0f;   /* a through-mode coordinate is not a projected one (GeVtx.proj) */
    k->clip.u = v->u; k->clip.v = v->v;
    k->clip.fog = k->clip.fog_arg = v->fog;
    k->clip.r = v->r; k->clip.g = v->g; k->clip.b = v->b; k->clip.a = v->a;
    k->through = 1;
    k->hx = v->x; k->hy = v->y;
    k->screen = *v;
}

/* Keep what a PRIM of type 7 after this one would go on with. Runs after the draw and before any other
 * command, so the state is still the draw's. */
static void prim_keep_tail(const DrawPrimCtx *c) {
    const int t = c->total;
    int keep[2], n = 0;
    s_prim_tail.type = c->type;
    s_prim_tail.odd = c->odd;
    s_prim_tail.n = 0;
    switch (c->type) {
        case 1: case 6: if (t & 1) keep[n++] = t - 1; break;
        case 2: if (t > 0) keep[n++] = t - 1; break;
        case 3: for (int i = t - t % 3; i < t; i++) keep[n++] = i; break;
        case 4:
            for (int i = t > 2 ? t - 2 : 0; i < t; i++) keep[n++] = i;
            if (t > 2) s_prim_tail.odd ^= t & 1;
            break;
        case 5: if (t > 0) keep[n++] = 0; if (t > 1) keep[n++] = t - 1; break;
        default: break;                                              /* points leave nothing */
    }
    if (!n) return;
    for (int k = 0; k < n; k++) {
        PrimKept *o = &s_prim_tail.v[k];
        const int i = keep[k] - c->npend;
        if (i < 0) { *o = c->pend[keep[k]]; continue; }
        uint32_t vi = (uint32_t)i;
        if (c->idxfmt) {
            /* A list whose indices end outside guest memory leaves nothing to go on with. */
            const uint32_t size = 1u << (c->idxfmt - 1);
            if (!sr_inrange_n(c->ibase + vi * size, size)) return;
            vi = index_value(c->ibase, c->idxfmt, i);
        }
        const uint32_t addr = c->vbase + vi * (uint32_t)c->vf.stride;
        if (!sr_inrange_n(addr, (uint32_t)c->vf.stride)) return;     /* nor does a vertex out there */
        if (c->vf.through) {
            Vtx v;
            if (!s_prim_last.n) load_vtx(addr, &c->vf, &v);
            prim_kept_from_vtx(o, s_prim_last.n ? &s_prim_last.vtx[k] : &v);
        } else {
            CVtx v;
            if (!s_prim_last.n) transform_vtx_clip(addr, &c->vf, &v);
            prim_kept_from_clip(o, c->type, s_prim_last.n ? &s_prim_last.clip[k] : &v);
        }
    }
    s_prim_tail.n = n;
    memcpy(s_prim_tail.viewport_raw, ge.viewport_raw, sizeof s_prim_tail.viewport_raw);
    s_prim_tail.offsetx = ge.offsetx; s_prim_tail.offsety = ge.offsety;
    s_prim_tail.tex_w = ge.tex_w; s_prim_tail.tex_h = ge.tex_h;
}

/* The profiles count every vertex use of a draw as a decode (primitive_profile_note_draw,
 * draw_prim_note_profile). A kept vertex is a use that decodes nothing: take it out again. */
static void prim_note_kept_use(const DrawPrimCtx *c) {
    GeCpuProfileStats *s = &s_cpu_profile_stats;
    if (s_cpu_profile) s->vertex_decode_uses--;
    if (!s_primitive_profile_counting) return;
    s->primitive_profile_vertices--;
    s->primitive_profile_eligible[GE_PRIM_PROFILE_VERTEX_FETCH_DECODE]--;
    if (c->type >= 3 && c->type <= 5) s->primitive_profile_triangle_vertex_uses--;
    else                              s->primitive_profile_non_triangle_vertex_uses--;
    if (c->vf.through) {
        s->primitive_profile_through_vertex_uses--;
    } else {
        s->primitive_profile_transform_vertices--;
        s->primitive_profile_transform_vertex_uses--;
        s->primitive_profile_eligible[GE_PRIM_PROFILE_TRANSFORM]--;
        if (ge.lighting_enable) s->primitive_profile_eligible[GE_PRIM_PROFILE_LIGHTING]--;
    }
}

/* The address of vertex i of the primitive, one of this command's own (i >= npend). */
static uint32_t prim_vertex(const DrawPrimCtx *c, int i) {
    return prim_vtx_addr(c->vbase, c->ibase, c->idxfmt, i - c->npend, c->vf.stride);
}

/* Kept vertex i for a through-mode draw, whose coordinates are not over w. */
static void prim_kept_through(const DrawPrimCtx *c, int i, Vtx *o) {
    prim_note_kept_use(c);
    *o = c->pend[i].screen;
    o->u = c->pend[i].clip.u; o->v = c->pend[i].clip.v;
    if (o->proj) ge_tex_divide(1, c->pend[i].clip.q, ge.tex_w, ge.tex_h, &o->u, &o->v);
    o->rw = 1.0f; o->fog = 1.0f;
    o->proj = 0; o->rq = 1.0f;
}

static void prim_load_vtx(const DrawPrimCtx *c, int i, Vtx *o) {
    if (__builtin_expect(i < c->npend, 0)) { prim_kept_through(c, i, o); return; }
    load_vtx(prim_vertex(c, i), &c->vf, o);
}

static void prim_transform_clip(const DrawPrimCtx *c, int i, CVtx *o) {
    if (__builtin_expect(i < c->npend, 0)) { prim_note_kept_use(c); *o = c->pend[i].clip; return; }
    transform_vtx_clip(prim_vertex(c, i), &c->vf, o);
}

static void prim_transform_clip_cached(const DrawPrimCtx *c, int i, CVtx *o) {
    if (__builtin_expect(i < c->npend, 0)) { prim_note_kept_use(c); *o = c->pend[i].clip; return; }
    transform_vtx_clip_cached(c->vbase, c->ibase, c->idxfmt, i - c->npend, &c->vf, o);
}

/* project_prim_cvtx of vertex i, which no plane cut: a kept one stays where it was drawn. */
static void prim_project(const DrawPrimCtx *c, int i, const CVtx *v, Vtx *o) {
    if (__builtin_expect(i < c->npend, 0)) *o = c->pend[i].screen;
    else project_prim_cvtx(c->type, v, o);
}

static int prim_transform_vtx(const DrawPrimCtx *c, int i, Vtx *o, unsigned *planes) {
    CVtx v;
    prim_transform_clip(c, i, &v);
    if (!project_point_vtx(&v, c->type != 0, o, planes)) return 0;
    if (i < c->npend) *o = c->pend[i].screen;
    return 1;
}

/* Profiling counters for one PRIM: vertex uses by primitive type (s_cpu_profile only). */
static void draw_prim_note_profile(int type, int count) {
    if (s_cpu_profile) {
        const uint64_t legacy_uses = ge_prim_vertex_refs(type, count);
        uint64_t uses = legacy_uses;
        if (type == 4 && strip_cache_enabled() && count >= 3) {
            uses = (uint64_t)count;
            s_cpu_profile_stats.strip_vertices_reused += legacy_uses - uses;
        }
        s_cpu_profile_stats.vertex_decode_uses += uses;
        s_cpu_profile_stats.primitive_type[type]++;
    }
}

/* Through/transform command, vertex and sprite counts for the list. */
static void draw_prim_count_list(int type, int count, int total, const VFmt *vfp) {
    const VFmt vf = *vfp;
    if (vf.through) {
        g_ge_list_through_cmds++;
        g_ge_list_through_vertices += (unsigned long)count;
        if (type == 6) g_ge_list_through_sprites += (unsigned long)(total / 2);
    } else {
        g_ge_list_transform_cmds++;
        g_ge_list_transform_vertices += (unsigned long)count;
        if (type == 6) g_ge_list_transform_sprites += (unsigned long)(total / 2);
    }
}

/* Through-mode PRIM (2D, screen coordinates): points, lines, triangles and sprites. */
static void draw_prim_through(const DrawPrimCtx *cx) {
    const int type = cx->type;
    const int count = cx->total;
    const int idxfmt = cx->idxfmt;
    const unsigned long prim_index = cx->prim_index;
    const int watch_now = cx->watch_now;
    if (type == 0) {           /* points */
        for (int i = 0; i < count; i++) {
            Vtx a; prim_load_vtx(cx, i, &a);
            if (through_points_drawn()) draw_point_vtx(&a, 0);
        }
    } else if (type == 1 || type == 2) {   /* lines / line strip */
        for (int i = 1; i < count; i++) {
            if (type == 1 && (i & 1) == 0) continue;
            Vtx a, b;
            prim_load_vtx(cx, i - 1, &a);
            prim_load_vtx(cx, i, &b);
            draw_line_vtx(&a,&b,0);
        }
    } else if (type == 3 || type == 4 || type == 5) {
        int cache_strip = type == 4 && strip_cache_enabled() && count >= 3;
        Vtx strip_prev[2];
        if (cache_strip) {
            prim_load_vtx(cx, 0, &strip_prev[0]);
            prim_load_vtx(cx, 1, &strip_prev[1]);
        }
        for (int i = 2; i < count; i++) {
            int i0, i1, i2;
            if      (type == 3) { if (i%3!=2) continue; i0=i-2; i1=i-1; i2=i; }
            else if (type == 4) { i0=i-2; i1=i-1; i2=i; }
            else                { i0=0;   i1=i-1; i2=i; }
            int tri_profile_slot = primitive_profile_claim_triangle();
            Vtx a, b, c;
            if (cache_strip) {
                a = strip_prev[0]; b = strip_prev[1];
                prim_load_vtx(cx, i2, &c);
                strip_prev[0] = strip_prev[1]; strip_prev[1] = c;
            } else {
                prim_load_vtx(cx, i0, &a);
                prim_load_vtx(cx, i1, &b);
                prim_load_vtx(cx, i2, &c);
            }
            if (type != 3 && i == count - 1) {   /* what a type 7 goes on with */
                s_prim_last.n = 2;
                s_prim_last.vtx[0] = type == 5 ? a : b;
                s_prim_last.vtx[1] = c;
            }
            uint64_t assembly_started = tri_profile_slot == 1 ? SR_HOST_CLOCK() : 0;
            /* Same submission-order culling as transform mode (the GE culls in through
             * mode too); strips alternate, provoking vertex stays last. */
            if (ge.cull_enable && !ge.clear) {
                int flip = ((ge.cull & 1) == 0) ^ ((type == 4) ? ((i + cx->odd) & 1) : 0);
                if (flip) { Vtx t = a; a = b; b = t; }
            }
#ifdef SR_GE_FRONTEND_PROFILE
            primitive_profile_note_assembly();
#endif
            if (assembly_started)
                primitive_profile_end(GE_PRIM_PROFILE_ASSEMBLY, assembly_started);
            primitive_profile_finish_total();
            if (s_motion_tap) motion_tap_tri_through(type, i + cx->odd, i0, i1, i2, &a, &b, &c);
            raster_tri_and_wings(&a,&b,&c,0);
        }
    } else if (type == 6) {   /* sprites */
        for (int i = 1; i < count; i += 2) {
            Vtx p0, p1;
            const VFmt *vf = &cx->vf;
            const int kept = i - 1 < cx->npend;
            uint32_t va0 = kept ? 0u : prim_vertex(cx, i - 1);
            uint32_t va1 = prim_vertex(cx, i);
            if (kept) { prim_kept_through(cx, i - 1, &p0); va0 = va1; }   /* it has no address any more */
            else load_vtx(va0, vf, &p0);
            load_vtx(va1, vf, &p1);
            if (watch_now) {
                int xa=(int)fminf(p0.x,p1.x), xb=(int)fmaxf(p0.x,p1.x);
                int ya=(int)fminf(p0.y,p1.y), yb=(int)fmaxf(p0.y,p1.y);
                int area=(xb-xa)*(yb-ya);
                if (idxfmt||area>=4096) {
                    static int wn=0;
                    if (wn++<s_gewatch_limit)
                        fprintf(stderr,"GEWATCH frame=%" PRIu32 " prim=%lu spr idx=%d va=0x%08" PRIx32 "/0x%08" PRIx32 " area=%d rect=(%d,%d)-(%d,%d) uv=(%.0f,%.0f)-(%.0f,%.0f) color0=%02x%02x%02x%02x color1=%02x%02x%02x%02x tex=%d/0x%08" PRIx32 " %dx%d fmt=%" PRIu32 " func=0x%06" PRIx32 " blend=%d mode=0x%06" PRIx32 " fix=%06" PRIx32 "/%06" PRIx32 " mat=%06" PRIx32 " a=%d clear=0x%03" PRIx32 " fbp=0x%08" PRIx32 " vtype=0x%06" PRIx32 " off=(%.4g,%.4g)\n",
                            s_ge_frame,prim_index-1,idxfmt,va0,va1,area,xa,ya,xb,yb,p0.u,p0.v,p1.u,p1.v,
                            p0.a,p0.b,p0.g,p0.r,p1.a,p1.b,p1.g,p1.r,
                            ge.tex_enable,ge.tex_addr,ge.tex_w,ge.tex_h,ge.tex_fmt,ge.tex_func,
                            ge.blend_enable,ge.blend_mode,ge.blend_fixa,ge.blend_fixb,
                            ge.material,ge.material_alpha_set?ge.material_alpha:-1,ge.clear_mode,
                            ge.fbp,ge.vtype,
                            (float)(ge.offsetx&0xFFFF)/16.0f,
                            (float)(ge.offsety&0xFFFF)/16.0f);
                }
            }
            {
                int xa=(int)fminf(p0.x,p1.x), xb=(int)fmaxf(p0.x,p1.x);
                int ya=(int)fminf(p0.y,p1.y), yb=(int)fmaxf(p0.y,p1.y);
                uint32_t xwidth = vf->pos_fmt == 3 ? 4u :
                                  (vf->pos_fmt == 2 ? 2u : 1u);
                ge_arm_rect_maybe(xa,ya,xb,yb,va0,va1,
                                  (uint32_t)vf->stride,
                                  (uint32_t)vf->pos_off, xwidth);
            }
            if (s_gelog&&(ge.tex_enable&&!ge.clear)) { static int sn=0; if(sn++<12)
                fprintf(stderr,"  texspr (%.0f,%.0f)-(%.0f,%.0f) uv(%.0f,%.0f)-(%.0f,%.0f) tex=0x%08" PRIx32 " %dx%d fmt=%" PRIu32 " bufw=%" PRIu32 "\n",
                    p0.x,p0.y,p1.x,p1.y,p0.u,p0.v,p1.u,p1.v,ge.tex_addr,ge.tex_w,ge.tex_h,ge.tex_fmt,ge.tex_bufw); }
            if (s_motion_tap) motion_tap_sprite_through(i, &p0, &p1);
            fill_sprite_and_wings(&p0,&p1,0);
        }
    }
    s_primitive_profile_counting = 0;
    primitive_profile_clear_pending();
}

/* SR_VDUMP: raw vertex bytes and every decoded attribute of the first draws per vtype. */
static void draw_prim_trace_vdump(const DrawPrimCtx *c) {
    const int type = c->type;
    const int count = c->count;
    const int idxfmt = c->idxfmt;
    VFmt vf = c->vf;
    const uint32_t vbase = c->vbase;
    const uint32_t ibase = c->ibase;
    /* SR_VDUMP=1: for the first 2 transform-mode draws of each distinct vtype, dump the raw
     * vertex bytes and every decoded attribute plus the post-T&L color, so shading bugs can be
     * separated into decode vs. transform vs. lighting without a debugger attached. */
    {
        static int vdump = -1;
        if (vdump < 0) vdump = getenv("SR_VDUMP") ? 1 : 0;
        if (vdump) {
            static uint32_t seen_vt[16]; static int seen_n[16]; static int seen_cnt = 0;
            /* Re-arm once per 60-frame stat window so later scenes (hangar aircraft, mission
             * terrain) get vertex dumps too, not just the first menu that used the vtype. */
            static uint32_t vd_win = 0;
            if (s_ge_frame / 60 != vd_win) {
                vd_win = s_ge_frame / 60;
                for (int si = 0; si < seen_cnt; si++) seen_n[si] = 0;
            }
            int slot = -1;
            for (int si = 0; si < seen_cnt; si++) if (seen_vt[si] == ge.vtype) { slot = si; break; }
            if (slot < 0 && seen_cnt < 16) { slot = seen_cnt++; seen_vt[slot] = ge.vtype; seen_n[slot] = 0; }
            if (slot >= 0 && seen_n[slot] < 2) {
                seen_n[slot]++;
                fprintf(stderr, "VDUMP f=%" PRIu32 " type=%d count=%d vtype=0x%06" PRIx32 " stride=%d offs[w=%d tc=%d col=%d nrm=%d pos=%d] lit=%d gouraud=%d fog=%d tmm=0x%03" PRIx32 "\n",
                        s_ge_frame, type, count, ge.vtype, vf.stride, vf.w_n ? vf.w_off : -1,
                        vf.tc_off, vf.col_off, vf.nrm_off, vf.pos_off,
                        ge.lighting_enable, ge.shade_gouraud, ge.fog_enable, ge.tex_map_mode);
                if (vf.w_n)
                    fprintf(stderr, "  bone0=[%.3g %.3g %.3g; %.3g %.3g %.3g; %.3g %.3g %.3g; %.3g %.3g %.3g]\n",
                            ge.bone[0], ge.bone[1], ge.bone[2], ge.bone[3], ge.bone[4], ge.bone[5],
                            ge.bone[6], ge.bone[7], ge.bone[8], ge.bone[9], ge.bone[10], ge.bone[11]);
                int nv = count < 6 ? count : 6;
                for (int i = 0; i < nv; i++) {
                    uint32_t a = prim_vtx_addr(vbase, ibase, idxfmt, i, vf.stride);
                    char hex[3*32 + 1]; int hn = vf.stride < 32 ? vf.stride : 32;
                    for (int k = 0; k < hn; k++) snprintf(hex + 3*k, 4, "%02x ", MEM_R8(a + (uint32_t)k));
                    hex[3*hn] = 0;
                    float px, py, pz, nx = 0, ny = 0, nz = 0, u = 0, tv = 0, w0 = 0;
                    int r, g, b, al;
                    read_pos(a, &vf, &px, &py, &pz);
                    read_color(a, &vf, &r, &g, &b, &al);
                    if (vf.nrm_off >= 0) read_nrm(a, &vf, &nx, &ny, &nz);
                    if (vf.tc_off >= 0) read_tc(a, &vf, &u, &tv);
                    if (vf.w_n) { float ws[8]; read_weights(a, &vf, ws); w0 = ws[0]; }
                    CVtx cv2; transform_vtx_clip(a, &vf, &cv2);
                    fprintf(stderr, "  v%d @0x%08" PRIx32 " [%s] pos=(%.4g,%.4g,%.4g) uv=(%.3g,%.3g) col=%02x%02x%02x%02x nrm=(%.3g,%.3g,%.3g) w0=%.3g -> cw=%.4g lit=%02x%02x%02x%02x uvT=(%.3g,%.3g) fog=%.3g\n",
                            i, a, hex, px, py, pz, u, tv, r, g, b, al, nx, ny, nz, w0,
                            cv2.cw, cv2.r, cv2.g, cv2.b, cv2.a, cv2.u, cv2.v, cv2.fog);
                }
            }
        }
    }
}

/* Transform-mode diagnostics (SR_RTRACE, GE3D, GEWATCH, SR_VDUMP). Returns whether this
 * draw is being traced triangle by triangle (`rt`). */
static int draw_prim_trace_transform(const DrawPrimCtx *c) {
    const int type = c->type;
    const int count = c->count;
    const int idxfmt = c->idxfmt;
    VFmt vf = c->vf;
    const uint32_t vbase = c->vbase;
    const uint32_t ibase = c->ibase;
    const int watch_now = c->watch_now;
    dump_xform_debug(vbase, ibase, idxfmt, &vf, type, count);
    if (s_rtrace < 0) {
        s_rtrace = getenv("SR_RTRACE") ? 1 : 0;
        const char *rf = getenv("SR_RTRACE_FRAMES");
        if (rf) { s_rt_fbudget = atoi(rf); if (s_rt_fbudget <= 0) s_rt_fbudget = 2; }
    }
    int rt = 0;
    if (s_rtrace) {
        if (s_ge_frame != s_rt_cur_frame) {
            s_rt_cur_frame = s_ge_frame;
            s_rt_active = s_rt_frames < s_rt_fbudget;
            if (s_rt_active) {
                s_rt_frames++;
                s_rt_draws_f = 0;
                who_init();
                fprintf(stderr, "RTRACE f=%" PRIu32 " BEGIN fbp=0x%08" PRIx32 "/%" PRIu32 " fmt=%" PRIu32 " zbp=0x%08" PRIx32 " dclip=%" PRIu32 " probe=(%d,%d)\n",
                        s_ge_frame, ge.fbp, ge.fbw, ge.fbfmt, ge.zbp, ge.depth_clip, s_who_x, s_who_y);
            }
        }
        rt = s_rt_active && s_rt_draws_f < 4000;
        if (rt) s_rt_draws_f++;
    }
    s_rt_draw++;
    if (s_stat_on > 0 && ((ge.vtype >> 9) & 3)) s_stat.skin++;   /* weighted (count field is n-1) */
    /* One line per DISTINCT transform-mode draw signature per stat window: enumerates every
     * unique 3D draw in a scene (type/count/vtype/texture), not just the first few calls. */
    if (s_stat_on > 0 && s_ge3d < 48) {
        uint32_t sig = (uint32_t)type ^ ((uint32_t)count << 3) ^ (ge.vtype << 13) ^ ge.tex_addr ^ (ge.tex_enable ? 0x80000000u : 0);
        int seen = 0;
        for (int si = 0; si < s_ge3d; si++) if (s_ge3d_sigs[si] == sig) { seen = 1; break; }
        if (!seen) {
            s_ge3d_sigs[s_ge3d++] = sig;
            fprintf(stderr, "GE3D f=%" PRIu32 " type=%d count=%d vtype=0x%06" PRIx32 " tex=%d/0x%08" PRIx32 " fmt=%" PRIu32 " lit=%d atest=%d/0x%06" PRIx32 " blend=%d/%06" PRIx32 " world_t=(%.4g,%.4g,%.4g) fog=%d/%g/%g/0x%06" PRIx32 "\n",
                    s_ge_frame, type, count, ge.vtype, ge.tex_enable, ge.tex_addr, ge.tex_fmt,
                    ge.lighting_enable, ge.atest_enable, ge.atest, ge.blend_enable, ge.blend_mode,
                    ge.world[9], ge.world[10], ge.world[11],
                    ge.fog_enable, ge.fog_end, ge.fog_slope, ge.fog_color);
            if (ge.lighting_enable)
                fprintf(stderr, "GE3D+ mupd=%" PRIu32 " amb=0x%06" PRIx32 "/%d mat_a=0x%06" PRIx32 " mat_d=0x%06" PRIx32 " mat_e=0x%06" PRIx32 " texfunc=0x%06" PRIx32 " L0=%d/0x%03" PRIx32 " ac=0x%06" PRIx32 " dc=0x%06" PRIx32 " pos=(%.3g,%.3g,%.3g) L1=%d L2=%d L3=%d\n",
                        ge.mat_update, ge.amb_color, ge.amb_alpha, ge.material, ge.mat_diffuse,
                        ge.mat_emissive, ge.tex_func, ge.light_on[0], ge.light_type[0],
                        ge.light_acol[0], ge.light_dcol[0],
                        ge.light_pos[0][0], ge.light_pos[0][1], ge.light_pos[0][2],
                        ge.light_on[1], ge.light_on[2], ge.light_on[3]);
        }
    }
    if (watch_now) {
        static int xn=0;
        if (xn++<s_gewatch_limit)
            fprintf(stderr,"GEWATCH frame=%" PRIu32 " xform type=%d count=%d vtype=0x%06" PRIx32 " idx=%d vaddr=0x%08" PRIx32 " iaddr=0x%08" PRIx32 "\n",
                s_ge_frame,type,count,ge.vtype,idxfmt,vbase,ibase);
    }

    draw_prim_trace_vdump(c);
    return rt;
}

/* Transform-mode points. */
static void draw_prim_xform_points(const DrawPrimCtx *c) {
    const int count = c->total;
    for (int i = 0; i < count; i++) {
        Vtx a;
        unsigned planes = 15;
        if (!prim_transform_vtx(c, i, &a, &planes)) continue;
        draw_point_vtx(&a, 1);
    }
}

/* Transform-mode lines and line strips (PPSSPP Clipper::ProcessLine acceptance). */
static void draw_prim_xform_lines(const DrawPrimCtx *c) {
    const int type = c->type;
    const int count = c->total;
    if (s_stat_on > 0) s_stat.line3d += (unsigned long)(count > 0 ? count - 1 : 0);
    for (int i = 1; i < count; i++) {
        if (type == 1 && (i & 1) == 0) continue;
        CVtx ca, cb;
        prim_transform_clip(c, i - 1, &ca);
        prim_transform_clip(c, i, &cb);
        /* PSP line acceptance (PPSSPP Clipper::ProcessLine): same drop rules as triangles. */
        if (ca.oor || cb.oor || (outside_xy(&ca) & outside_xy(&cb))) { s_stat.nearclip++; continue; }
        if (ca.cw < 0.0f && cb.cw < 0.0f) { s_stat.nearclip++; continue; }
        if (!ge.depth_clip && (ca.ozp + ca.ozn + cb.ozp + cb.ozn) > 0) { s_stat.nearclip++; continue; }
        if ((ca.ozp + cb.ozp) >= 2 || (ca.ozn + cb.ozn) >= 2) { s_stat.nearclip++; continue; }
        float da = clip_d_nearz(&ca), db2 = clip_d_nearz(&cb);
        if (da < 0.0f && db2 < 0.0f) {
            s_stat.nearclip++;
            CVtx both[2]; both[0] = ca; both[1] = cb;
            s_primitive_profile_counting = 0;
            uint32_t dump_addr = prim_vertex(c, i - 1 < c->npend ? i : i - 1);
            s_primitive_profile_counting = s_primitive_profile;
            near_dump("line", dump_addr, &c->vf, both, 2);
            continue;
        }
        if (da < 0.0f)       { CVtx t; clip_lerp_cvtx(&ca,&cb, da/(da-db2), &t); ca=t; }
        else if (db2 < 0.0f) { CVtx t; clip_lerp_cvtx(&cb,&ca, db2/(db2-da), &t); cb=t; }
        if (ca.cw <= NEAR_W || cb.cw <= NEAR_W) { s_stat.nearclip++; continue; }
        if (ca.nf || cb.nf) { s_stat.nonfinite++; continue; }
        /* PPSSPP ProcessLine: clip-created endpoints outside the screen grid kill the line. */
        if (clip_vtx_out_of_range(&ca) || clip_vtx_out_of_range(&cb)) { s_stat.nearclip++; continue; }
        Vtx a, b;
        if (da < 0.0f) project_line_cvtx(&ca,&a);   /* cut: not vertex i - 1 any more */
        else prim_project(c, i - 1, &ca, &a);
        project_line_cvtx(&cb,&b);
        draw_line_vtx(&a,&b,1);
    }
}

/* Transform-mode triangles, strips and fans: transform, cull, accept or clip, project and
 * rasterise (PPSSPP Clipper::ProcessTriangle). `rt` is the SR_RTRACE per-draw flag. */
static void draw_prim_xform_triangles(const DrawPrimCtx *cx, int rt) {
    const int type = cx->type;
    const int count = cx->total;
    const int idxfmt = cx->idxfmt;
    const uint32_t vbase = cx->vbase;
    const uint32_t ibase = cx->ibase;
    /* SR_RTRACE per-draw bookkeeping: per-reason triangle counters plus a snapshot of the
     * pixel-level stat counters so the TRIDRW+ line can report this draw's pixel outcome. */
    enum { D_DRAW, D_OOR, D_WNEG, D_ZOUT, D_ZSAME, D_NEARALL, D_CWLOW, D_CLIP, D_NONFINITE };
    static const char *dec_name[9] =
        { "DRAW", "drop-oor", "drop-wneg", "drop-zout", "drop-zsame", "drop-nearall", "drop-cwlow", "CLIP",
          "drop-nonfinite" };
    unsigned long dcnt[9] = {0,0,0,0,0,0,0,0,0};
    struct { unsigned long tri3d, cull, zfail, afail, px3d, zrange, deg3d, blk3d; } st0;
    st0.tri3d = s_stat.tri3d; st0.cull = s_stat.cull; st0.zfail = s_stat.zfail;
    st0.afail = s_stat.afail; st0.px3d = s_stat.px3d; st0.zrange = s_stat.zrange;
    st0.deg3d = s_stat.deg3d; st0.blk3d = s_stat.blk3d;
    int tlogged = 0;
    float roffx = (float)(ge.offsetx & 0xFFFF) / 16.0f;
    float roffy = (float)(ge.offsety & 0xFFFF) / 16.0f;
    if (rt) {
        fprintf(stderr, "TRIDRW f=%" PRIu32 " d=%" PRIu32 " fbp=0x%08" PRIx32 "/%" PRIu32 " zbp=0x%08" PRIx32 "/%" PRIu32 " type=%d n=%d vtype=0x%06" PRIx32 " idx=%d va=0x%08" PRIx32 " ia=0x%08" PRIx32 " "
                "tex=%d/0x%08" PRIx32 " %dx%d fmt=%" PRIu32 " bufw=%" PRIu32 " sw=%d tfunc=0x%06" PRIx32 " tmm=0x%03" PRIx32 " lit=%d gou=%d "
                "zt=%d/%d zw=%d zr=[%" PRIu32 ",%" PRIu32 "] at=%d/0x%06" PRIx32 " bl=%d/%06" PRIx32 "/%06" PRIx32 "/%06" PRIx32 " cull=%d/%" PRIu32 " clr=0x%03" PRIx32 " "
                "dclip=%" PRIu32 " fog=%d vp=[%.4g,%.4g,%.4g|%.4g,%.4g,%.4g] off=(%.4g,%.4g) sc=(%d,%d)-(%d,%d) "
                "wt=(%.4g,%.4g,%.4g) vt=(%.4g,%.4g,%.4g)\n",
                s_ge_frame, s_rt_draw, ge.fbp, ge.fbw, ge.zbp, ge.zbw, type, count, ge.vtype, idxfmt, vbase, ibase,
                ge.tex_enable, ge.tex_addr, ge.tex_w, ge.tex_h, ge.tex_fmt, ge.tex_bufw,
                ge.tex_swizzle, ge.tex_func, ge.tex_map_mode, ge.lighting_enable, ge.shade_gouraud,
                ge.ztest_enable, (int)(ge.ztest & 7), !ge.zwrite_disable, ge.minz, ge.maxz,
                ge.atest_enable, ge.atest, ge.blend_enable, ge.blend_mode, ge.blend_fixa, ge.blend_fixb,
                ge.cull_enable, ge.cull, ge.clear_mode, ge.depth_clip, ge.fog_enable,
                decode_float24(ge.viewport_raw[0]), decode_float24(ge.viewport_raw[1]),
                decode_float24(ge.viewport_raw[2]), decode_float24(ge.viewport_raw[3]),
                decode_float24(ge.viewport_raw[4]), decode_float24(ge.viewport_raw[5]),
                roffx, roffy, ge.scis_x1, ge.scis_y1, ge.scis_x2, ge.scis_y2,
                ge.world[9], ge.world[10], ge.world[11], ge.view[9], ge.view[10], ge.view[11]);
    }
    int cache_strip = type == 4 && strip_cache_enabled() && count >= 3;
    CVtx strip_prev[2];
    vertex_cache_begin_draw(idxfmt != 0 || type == 5 || (type == 4 && !cache_strip));
    if (cache_strip) {
        prim_transform_clip_cached(cx, 0, &strip_prev[0]);
        prim_transform_clip_cached(cx, 1, &strip_prev[1]);
    }
    for (int i = 2; i < count; i += type == 3 ? 3 : 1) {
        int i0 = type == 5 ? 0 : i - 2, i1 = i - 1, i2 = i;
        int tri_profile_slot = primitive_profile_claim_triangle();
        CVtx cv[3], cl[4];
        if (cache_strip) {
            cv[0] = strip_prev[0]; cv[1] = strip_prev[1];
            prim_transform_clip_cached(cx, i2, &cv[2]);
            strip_prev[0] = strip_prev[1]; strip_prev[1] = cv[2];
        } else {
            prim_transform_clip_cached(cx, i0, &cv[0]);
            prim_transform_clip_cached(cx, i1, &cv[1]);
            prim_transform_clip_cached(cx, i2, &cv[2]);
        }
        if (type != 3 && i == count - 1) {   /* what a type 7 goes on with */
            s_prim_last.n = 2;
            s_prim_last.clip[0] = cv[type == 5 ? 0 : 1];
            s_prim_last.clip[1] = cv[2];
        }

        uint64_t acceptance_started = tri_profile_slot == 0 ? SR_HOST_CLOCK() : 0;

        /* Culling via submission order (PPSSPP TransformUnit::SendTriangle): the
         * rasterizer keeps only positive-winding triangles, so cull mode 0 (CW front)
         * reverses the order, and STRIPS flip it again on every other triangle because
         * strip triangles alternate winding (cullType ^ wind). Without the parity flip
         * every second strip triangle is culled wrongly and back faces leak through —
         * meshes dissolve into scattered triangles. The last vertex (provoking, used
         * for flat shading) stays in place. */
        const int swapped = ge.cull_enable && !ge.clear &&
                            (((ge.cull & 1) == 0) ^ ((type == 4) ? ((i + cx->odd) & 1) : 0));
        if (swapped) { CVtx t = cv[0]; cv[0] = cv[1]; cv[1] = t; }

        /* PSP triangle acceptance (PPSSPP Clipper::ProcessTriangle). The hardware DROPS
         * whole triangles rather than clipping when vertices leave the screen grid or the
         * z range; games rely on it (effect passes, behind-camera geometry). Drawing them
         * (the old behaviour) scattered runaway triangles across the scene. */
        int dec = D_DRAW;
        const int whole = tri_unclipped(cv);
        /* Fail closed on a non-finite clip/screen position FIRST: the out-of-range and
         * z tests below all compare false against NaN, so a NaN vertex would otherwise be
         * accepted and rasterized with NaN edge functions (unbounded, garbage coverage).
         * The PSP's own answer for such a vertex is NOT_MEASURED, so the primitive is
         * dropped and counted rather than given an invented screen result. */
        if (cv[0].nf || cv[1].nf || cv[2].nf) dec = D_NONFINITE;
        else if (cv[0].oor || cv[1].oor || cv[2].oor) dec = D_OOR;
        else if (cv[0].cw < 0.0f && cv[1].cw < 0.0f && cv[2].cw < 0.0f) dec = D_WNEG;
        else {
            int zp = cv[0].ozp + cv[1].ozp + cv[2].ozp;
            int zn = cv[0].ozn + cv[1].ozn + cv[2].ozn;
            if (!ge.depth_clip && !whole && zp + zn > 0) dec = D_ZOUT;
            else if (zp >= 3 || zn >= 3) dec = D_ZSAME;
        }
        if (dec == D_DRAW && !whole) {
            int inside = (clip_d_nearz(&cv[0]) >= 0.0f) + (clip_d_nearz(&cv[1]) >= 0.0f) +
                         (clip_d_nearz(&cv[2]) >= 0.0f);
            if (inside == 3) {
                if (!tri_projectable(cv)) dec = D_CWLOW;
            } else if (!inside) {
                dec = D_NEARALL;
            } else {
                dec = D_CLIP;   /* crosses the z >= -w plane: clip and fan */
            }
        }
        /* Fill can still use geometry beyond a side of the PSP screen. Keep
         * that copy out of the guest framebuffer and the motion tap. */
        /* An inside corner rules out every shared plane. */
        unsigned planes = outside_xy(&cv[0]);
        if (planes) planes &= outside_xy(&cv[1]);
        if (planes) planes &= outside_xy(&cv[2]);
        if (planes && (dec == D_DRAW || dec == D_CLIP)) {
            if (s_wide_d && !(planes & 12) && dec == D_DRAW) {
                Vtx a, b, c;
                prim_project(cx, swapped ? i1 : i0, &cv[0], &a);
                prim_project(cx, swapped ? i0 : i1, &cv[1], &b);
                project_corner_cvtx(&cv[2], &c);
                wide_fresh();
                s_wide_run.count = 0;
                wide_tri(&a, &b, &c, 1);
            }
            dec = D_OOR;
        }
        dcnt[dec]++;
        if (s_primitive_profile_counting) {
            if (dec == D_DRAW) s_cpu_profile_stats.primitive_profile_transform_triangles_drawn++;
            else if (dec == D_CLIP) s_cpu_profile_stats.primitive_profile_transform_triangles_clipped++;
            else s_cpu_profile_stats.primitive_profile_transform_triangles_rejected++;
        }
        if (dec != D_DRAW && dec != D_NONFINITE) s_stat.nearclip++;
        if (dec == D_NONFINITE) s_stat.nonfinite++;
        int clip_m = -1, tri[2][3], tris = 0;
        if (dec == D_CLIP)
            clip_m = clip_near_tris(cv, swapped, cl, tri, &tris);
        if (acceptance_started)
            primitive_profile_end(GE_PRIM_PROFILE_CLIPPING_ACCEPTANCE, acceptance_started);
        /* Motion tap: every assembled triangle with its decision, dropped ones included, so a
         * triangle ge.c drew in one of two frames is known to exist in the other. */
        if (s_motion_tap)
            motion_tap_tri_clip(type, i + cx->odd, i0, i1, i2, cv, dec == D_DRAW ? GE_MOTION_DRAW :
                                dec == D_CLIP ? GE_MOTION_CLIP : GE_MOTION_DROP);

        /* TRIDEC: per-triangle decision log. First 12 per draw, plus EVERY triangle whose
         * screen bbox covers the SR_PIXWHO probe pixel (drawn or dropped) — the probe
         * coverage test treats any cw<=0 vertex as unbounded (could project anywhere). */
        if (rt) {
            int probe = 0;
            if (s_who_x >= 0) {
                float bx0 = 1e30f, bx1 = -1e30f, by0 = 1e30f, by1 = -1e30f;
                int unbounded = 0;
                for (int k = 0; k < 3; k++) {
                    if (cv[k].cw <= 0.0f) { unbounded = 1; continue; }
                    float px = cv[k].sx - roffx, py = cv[k].sy - roffy;
                    if (px < bx0) bx0 = px;
                    if (px > bx1) bx1 = px;
                    if (py < by0) by0 = py;
                    if (py > by1) by1 = py;
                }
                if (unbounded) probe = 1;
                else probe = (bx0 <= (float)s_who_x + 1 && bx1 >= (float)s_who_x - 1 &&
                              by0 <= (float)s_who_y + 1 && by1 >= (float)s_who_y - 1);
            }
            if (probe || tlogged < 12) {
                tlogged++;
                fprintf(stderr, "TRIDEC f=%" PRIu32 " d=%" PRIu32 " i=%d %s%s"
                        " v0[c=(%.4g,%.4g,%.4g,%.4g) s=(%.1f,%.1f,%.0f) f=%d%d%d rgba=%d,%d,%d,%d uv=(%.3g,%.3g)]"
                        " v1[c=(%.4g,%.4g,%.4g,%.4g) s=(%.1f,%.1f,%.0f) f=%d%d%d rgba=%d,%d,%d,%d uv=(%.3g,%.3g)]"
                        " v2[c=(%.4g,%.4g,%.4g,%.4g) s=(%.1f,%.1f,%.0f) f=%d%d%d rgba=%d,%d,%d,%d uv=(%.3g,%.3g)]\n",
                        s_ge_frame, s_rt_draw, i, dec_name[dec], probe ? " PROBE" : "",
                        cv[0].cx, cv[0].cy, cv[0].cz, cv[0].cw, cv[0].sx - roffx, cv[0].sy - roffy, cv[0].sz,
                        cv[0].oor, cv[0].ozp, cv[0].ozn, cv[0].r, cv[0].g, cv[0].b, cv[0].a, cv[0].u, cv[0].v,
                        cv[1].cx, cv[1].cy, cv[1].cz, cv[1].cw, cv[1].sx - roffx, cv[1].sy - roffy, cv[1].sz,
                        cv[1].oor, cv[1].ozp, cv[1].ozn, cv[1].r, cv[1].g, cv[1].b, cv[1].a, cv[1].u, cv[1].v,
                        cv[2].cx, cv[2].cy, cv[2].cz, cv[2].cw, cv[2].sx - roffx, cv[2].sy - roffy, cv[2].sz,
                        cv[2].oor, cv[2].ozp, cv[2].ozn, cv[2].r, cv[2].g, cv[2].b, cv[2].a, cv[2].u, cv[2].v);
            }
        }

        if (dec == D_DRAW) {
            Vtx a, b, c;
            uint64_t assembly_started = tri_profile_slot == 1 ? SR_HOST_CLOCK() : 0;
#ifdef SR_GE_FRONTEND_PROFILE
            primitive_profile_note_assembly();
#endif
            prim_project(cx, swapped ? i1 : i0, &cv[0], &a);
            prim_project(cx, swapped ? i0 : i1, &cv[1], &b);
            project_corner_cvtx(&cv[2], &c);   /* i2 is 2 or more, so never a kept vertex */
            if (assembly_started)
                primitive_profile_end(GE_PRIM_PROFILE_ASSEMBLY, assembly_started);
            primitive_profile_finish_total();
            raster_tri_and_wings(&a,&b,&c,1);
        } else if (dec == D_CLIP) {
            int m = clip_m;
            if (m >= 3) {
                /* PPSSPP discards each SUB-triangle whose vertices include a clip-created
                 * vertex that re-projects outside the screen grid (clip_vtx_out_of_range);
                 * the rest of the fan still draws. */
                Vtx p[4];
                int bad[4];
                uint64_t assembly_started = tri_profile_slot == 1 ? SR_HOST_CLOCK() : 0;
#ifdef SR_GE_FRONTEND_PROFILE
                primitive_profile_note_assembly();
#endif
                for (int k = 0; k < m && k < 4; k++) {
                    bad[k] = cl[k].nf || (cl[k].cw <= NEAR_W) || clip_vtx_out_of_range(&cl[k]);
                    if (!bad[k]) project_corner_cvtx(&cl[k], &p[k]);
                }
                if (assembly_started)
                    primitive_profile_end(GE_PRIM_PROFILE_ASSEMBLY, assembly_started);
                primitive_profile_finish_total();
                if (rt && tlogged <= 13) {
                    char buf[640]; size_t bn = 0;
                    buf[0] = '\0';
                    for (int k = 0; k < m && k < 4; k++)
                        bn = sr_buf_append(buf, sizeof(buf), bn,
                                           " p%d[c=(%.4g,%.4g,%.4g,%.4g)->(%.1f,%.1f,%.0f) bad=%d rgba=%d,%d,%d,%d]",
                                           k, cl[k].cx, cl[k].cy, cl[k].cz, cl[k].cw,
                                           bad[k] ? -1.0f : p[k].x, bad[k] ? -1.0f : p[k].y,
                                           bad[k] ? -1.0f : p[k].z, bad[k],
                                           cl[k].r, cl[k].g, cl[k].b, cl[k].a);
                    fprintf(stderr, "TRICLP f=%" PRIu32 " d=%" PRIu32 " i=%d m=%d%s\n",
                            s_ge_frame, s_rt_draw, i, m, buf);
                }
                for (int k = 0; k < tris; k++)
                    if (!bad[tri[k][0]] && !bad[tri[k][1]] && !bad[tri[k][2]]) {
                        if (s_motion_tap) s_motion_tap->fan(s_motion_tap->user, k);
                        raster_tri_and_wings(&p[tri[k][0]], &p[tri[k][1]], &p[tri[k][2]], 1);
                    }
            }
            if (m < 3)
                primitive_profile_finish_total();
        } else {
            primitive_profile_finish_total();
        }
    }
    if (rt) {
        fprintf(stderr, "TRIDRW+ f=%" PRIu32 " d=%" PRIu32 " tris=%lu draw=%lu clip=%lu drop[oor=%lu wneg=%lu zout=%lu "
                "zsame=%lu nearall=%lu cwlow=%lu nonfinite=%lu] rast=%lu cull=%lu deg=%lu px=%lu "
                "zfail=%lu afail=%lu zrange=%lu blk=%lu\n",
                s_ge_frame, s_rt_draw,
                dcnt[0]+dcnt[1]+dcnt[2]+dcnt[3]+dcnt[4]+dcnt[5]+dcnt[6]+dcnt[7]+dcnt[8],
                dcnt[D_DRAW], dcnt[D_CLIP], dcnt[D_OOR], dcnt[D_WNEG], dcnt[D_ZOUT],
                dcnt[D_ZSAME], dcnt[D_NEARALL], dcnt[D_CWLOW], dcnt[D_NONFINITE],
                s_stat.tri3d - st0.tri3d, s_stat.cull - st0.cull, s_stat.deg3d - st0.deg3d,
                s_stat.px3d - st0.px3d, s_stat.zfail - st0.zfail, s_stat.afail - st0.afail,
                s_stat.zrange - st0.zrange, s_stat.blk3d - st0.blk3d);
    }
}

/* Transform-mode sprites: two 3D corner vertices define an axis-aligned screen rect. */
static void draw_prim_xform_sprites(const DrawPrimCtx *c) {
    const int count = c->total;
    /* Sprites in transform mode: two 3D corner vertices define an axis-aligned screen rect.
     * The Z/depth comes from the second vertex. */
    for (int i = 1; i < count; i += 2) {
        Vtx p0, p1;
        unsigned planes = 15;
        if (!prim_transform_vtx(c, i - 1, &p0, &planes)) {
            if (s_motion_tap) motion_tap_sprite_clip(i, GE_MOTION_DROP);
            continue;
        }
        if (!prim_transform_vtx(c, i, &p1, &planes)) {
            if (s_motion_tap) motion_tap_sprite_clip(i, GE_MOTION_DROP);
            continue;
        }
        if (planes) {
            if (s_wide_d && !(planes & 12)) {
                wide_fresh();
                wide_sprite(&p0, &p1, 1);
            }
            if (s_motion_tap) motion_tap_sprite_clip(i, GE_MOTION_DROP);
            continue;
        }
        if (s_motion_tap) motion_tap_sprite_clip(i, GE_MOTION_DRAW);
        fill_sprite_and_wings(&p0,&p1,1);
    }
}

/* Motion tap: the PRIM's identity and the state its vertices are projected with. The index
 * bytes are handed over only where ge_ram_span gives them with no side effect; from anywhere
 * else the listener is told there are indices it cannot see. */
static void motion_tap_prim(const DrawPrimCtx *c, uint32_t list_addr, uint32_t cmd_addr) {
    GeMotionPrim p;
    memset(&p, 0, sizeof p);
    p.type = (uint8_t)c->type;
    p.through = c->vf.through ? 1u : 0u;
    p.count = (uint32_t)c->total;   /* what its triangles' positions index */
    p.vtype = ge.vtype;
    p.vbase = c->vbase;
    p.list_addr = list_addr;
    p.cmd_addr = cmd_addr;
    p.fbp = ge.fbp; p.fbw = ge.fbw; p.zbp = ge.zbp; p.zbw = ge.zbw;
    const int textured = ge.tex_enable && !ge.clear;
    p.tex_addr = textured ? ge.tex_addr : 0u;
    p.clut_addr = textured && ge.tex_fmt >= 4u && ge.tex_fmt <= 7u ? ge.clut_addr : 0u;
    if (ge.clear) {
        p.state_class = GE_MOTION_CLASS_CLEAR;
    } else {
        if (ge.blend_enable) p.state_class |= GE_MOTION_CLASS_BLEND;
        if (ge.ztest_enable) p.state_class |= GE_MOTION_CLASS_ZTEST;
        if (!ge.zwrite_disable) p.state_class |= GE_MOTION_CLASS_ZWRITE;
        if (ge.atest_enable) p.state_class |= GE_MOTION_CLASS_ATEST;
    }
    if (ge.depth_clip) p.flags |= GE_MOTION_PRIM_DEPTH_CLIP;
    if (ge.cull_enable && !ge.clear) p.flags |= GE_MOTION_PRIM_CULL;
    if (!ge.shade_gouraud || (ge.clear && c->type == 6)) p.flags |= GE_MOTION_PRIM_FLAT;
    if (ge.fog_enable && !ge_env_nofog()) p.flags |= GE_MOTION_PRIM_FOG;
    if (g_ge_whole_depth) p.flags |= GE_MOTION_PRIM_WHOLE_DEPTH;
    for (int k = 0; k < 6; k++) p.viewport[k] = decode_float24(ge.viewport_raw[k]);
    p.offset[0] = (float)(ge.offsetx & 0xFFFF) / 16.0f;
    p.offset[1] = (float)(ge.offsety & 0xFFFF) / 16.0f;
    p.view = ge.view;
    p.proj = ge.proj;
    if (c->idxfmt) {
        p.flags |= GE_MOTION_PRIM_INDEXED;
        p.ibase = c->ibase;
        p.index_size = (uint32_t)c->count << (c->idxfmt - 1);
        /* The indices of a primitive this command goes on with are not in its own. */
        p.index_bytes = c->npend ? NULL : ge_ram_span(c->ibase, p.index_size);
    }
    s_motion_corners = 0;
    s_motion_tap->prim(s_motion_tap->user, &p);
}

/* Transform-mode PRIM (3D, full T&L). */
static void draw_prim_transform(const DrawPrimCtx *c) {
    const int type = c->type;
    /* Diagnostics below may inspect vertices without submitting them; keep
     * those reads out of the sparse event population. */
    s_primitive_profile_counting = 0;
    primitive_profile_clear_pending();
    int rt = draw_prim_trace_transform(c);

    s_primitive_profile_counting = s_primitive_profile;
    if (type == 0) {           /* points */
        draw_prim_xform_points(c);
    } else if (type == 1 || type == 2) {   /* lines / line strip */
        draw_prim_xform_lines(c);
    } else if ((type == 3 || type == 4 || type == 5) &&
               !c->npend && ge_tnl_try_prim(type, c->count, &c->vf, c->vbase, c->ibase, c->idxfmt)) {
        /* Transformed, lit and drawn by the backend's GPU T&L (#318). */
    } else if (type == 3 || type == 4 || type == 5) {
        draw_prim_xform_triangles(c, rt);
    } else if (type == 6) {
        draw_prim_xform_sprites(c);
    }
    s_primitive_profile_counting = 0;
    primitive_profile_clear_pending();
}

static void draw_prim(uint32_t op, unsigned long prim_index, uint32_t list_addr, uint32_t cmd_addr) {
    g_frame_prims++;
    s_primitive_profile_counting = 0;
    primitive_profile_clear_pending();
    const int op_type = (op >> 16) & 7;
    int count = op & 0xFFFF;
    DrawPrimCtx c;
    c.type = op_type; c.count = count; c.idxfmt = (int)((ge.vtype >> 11) & 3u);
    decode_vtype(ge.vtype, &c.vf);
    c.vbase = ge.vaddr; c.ibase = ge.iaddr; c.prim_index = prim_index;
    const int resumed = prim_resume(&c);     /* type 7: the type and the vertices it goes on with */
    const int type = c.type;
    const VFmt vf = c.vf;
    const int gouraud = ge.shade_gouraud, fog = ge.fog_enable, tex = ge.tex_enable;
    if (op_type != 7) {
        s_prim_tail.flat = !gouraud;
        s_prim_tail.fog_enable = fog;
        s_prim_tail.tex_enable = tex;
    } else if (resumed) {
        ge.shade_gouraud = !s_prim_tail.flat;
        ge.fog_enable = s_prim_tail.fog_enable;
        ge.tex_enable = s_prim_tail.tex_enable;
        if (ge.tex_enable && !tex && c.npend) {
            const CVtx *last = &c.pend[c.npend - 1].clip;
            s_prim_uv.held = 1;
            s_prim_uv.u = last->u; s_prim_uv.v = last->v;
            s_prim_uv.q = last->q; s_prim_uv.proj = last->proj;
        }
    }
    draw_prim_note_profile(type, c.total);
    primitive_profile_note_draw(type, c.total, &vf);
    draw_prim_count_list(type, count, c.total, &vf);
#ifdef SR_GE_FRONTEND_PROFILE
    uint64_t draw_setup_started = primitive_profile_draw_setup_begin();
#endif
    if (s_gelog < 0) s_gelog = getenv("SR_GEDUMP") ? 1 : 0;
    if (s_gewatch < 0) s_gewatch = getenv("SR_GEWATCH") ? 1 : 0;
    if (s_gewatch_after < 0) { const char *p=getenv("SR_GEWATCH_AFTER"); s_gewatch_after=p?atoi(p):0; }
    if (s_gewatch_limit < 0) { const char *p=getenv("SR_GEWATCH_LIMIT"); s_gewatch_limit=p?atoi(p):240; if(s_gewatch_limit<=0)s_gewatch_limit=240; }
    int watch_now = s_gewatch && s_ge_frame >= (uint32_t)s_gewatch_after;
    c.watch_now = watch_now;
    const int idxfmt = c.idxfmt;
    if (s_gelog) {
        static int n=0, nthrough=0, ntransform=0;
        if (vf.through) nthrough++; else ntransform++;
        if (n++ < 40 || (!vf.through && ntransform < 20))
            fprintf(stderr, "GE PRIM type=%d count=%d vtype=0x%06" PRIx32 " through=%d idx=%d tex=%d fmt=%" PRIu32 " fbp=0x%08" PRIx32 " vaddr=0x%08" PRIx32 " iaddr=0x%08" PRIx32 " [thru=%d xform=%d]\n",
                op_type, count, ge.vtype, vf.through, idxfmt, ge.tex_enable, ge.tex_fmt, ge.fbp, ge.vaddr, ge.iaddr, nthrough, ntransform);
    }
    const uint32_t vbase = c.vbase, ibase = c.ibase;
    ge_advance_vertices((uint32_t)count);

    /* The scene record (ge_scene.h): one predicted branch without a consumer. */
    if (__builtin_expect(s_scene_fn != NULL, 0))
        ge_scene_emit(op_type, count, type >= 3 && type <= 5 ? ge_time_prim_count(type, c.total) : 0,
                      &vf, idxfmt, vbase, ibase, prim_index, list_addr, cmd_addr);

    /* Narrow transition harness (issue #69): one cached-gate check per draw, before any
     * vertex work; the helper keeps only weighted draws and emits one JSONL record. */
    ge_transition_trace_draw(op_type, count, &vf, prim_index, list_addr, cmd_addr, vbase, ibase);

    /* Observe both the through and transform frontends.  The optional frame gate
     * preserves the fixed distinct-texture budget for late deterministic scenes. */
    texdump_maybe();
    ge_note_mip_draw();

    ge_note_scanout_draw();
    if (sr_perf_enabled) sr_perf_note_render(ge.fbp, 1u);   /* the picture a present of fbp shows */
    s_prim_last.n = 0;
    /* ---- THROUGH-MODE (2D, screen coords) ---- */
#ifdef SR_GE_FRONTEND_PROFILE
    primitive_profile_draw_setup_end(draw_setup_started);
#endif
    if (s_motion_tap) motion_tap_prim(&c, list_addr, cmd_addr);
    if (resumed) carry_vertex(vbase, ibase, idxfmt, count, &vf);
    s_primitive_profile_through = vf.through;
    s_primitive_profile_counting = s_primitive_profile;
    if (vf.through) draw_prim_through(&c);
    else draw_prim_transform(&c);
    if (resumed) prim_keep_tail(&c);
    s_prim_uv.held = 0;
    ge.shade_gouraud = gouraud;
    ge.fog_enable = fog;
    ge.tex_enable = tex;
}

/* Immediate-mode vertex submission (GE commands 0xF0-0xF9). These commands are
 * distinct from VADDR/VDATA: VSCX..VSCV latch one screen-space vertex and VAP submits
 * it, either starting a primitive (VAP bits 10:8 = type 0-6, with the pipeline flags in
 * bits 23:11) or continuing the current one (type 7). PPSSPP model
 * (GPUCommon::Execute_ImmVertexAlphaPrim, and the software renderer's
 * TransformUnit::SubmitImmVertex): the flags of the starting VAP apply to the whole
 * primitive, and each vertex is assembled as it arrives, so a strip or fan keeps its
 * previous vertices across other commands and every primitive is drawn with the state
 * in effect when its last vertex is submitted. Vertices go to the same raster entry
 * points (and GPU hooks) as through-mode PRIM data. Not modelled: perspective Q (VTCQ),
 * the secondary colour (VSCV), fog on these vertices, the VAP clip flags (17:12), and VAP's
 * antialias flag (bit 11 in that model): an immediate line takes antialiasing from command
 * 0x25 like any other line (draw_line_vtx, #3325), and how the PSP combines the two is not
 * measured. */
#define GE_IMM_SHADING     0x00040000u
#define GE_IMM_CULLENABLE  0x00080000u
#define GE_IMM_CULLFACE    0x00100000u
#define GE_IMM_TEXTURE     0x00200000u
#define GE_IMM_FOG         0x00400000u
#define GE_IMM_DITHER      0x00800000u

static int s_imm_prim = -1;     /* primitive type 0-6 of the current stream, -1 before one */
static uint32_t s_imm_flags;    /* VAP flags of the vertex that started the stream */
static unsigned s_imm_n;        /* vertices submitted since the stream started */
static Vtx s_imm_win[3];        /* assembly window: pending vertices (fan: [0] is the hub) */

/* Draw one assembled primitive with the stream's flags in place of the list's. */
static void ge_imm_draw(int type, const Vtx *a, const Vtx *b, const Vtx *c, int flip) {
    const int old_tex = ge.tex_enable, old_cull = ge.cull_enable;
    const uint32_t old_cull_face = ge.cull;
    const int old_fog = ge.fog_enable, old_dither = ge.dither_enable;
    const int old_gouraud = ge.shade_gouraud;
    const uint32_t flags = s_imm_flags;

    ge.tex_enable = (flags & GE_IMM_TEXTURE) != 0u;
    ge.cull_enable = (flags & GE_IMM_CULLENABLE) != 0u;
    ge.cull = (flags & GE_IMM_CULLFACE) != 0u;
    ge.fog_enable = (flags & GE_IMM_FOG) != 0u;
    ge.dither_enable = (flags & GE_IMM_DITHER) != 0u;
    ge.shade_gouraud = (flags & GE_IMM_SHADING) != 0u;
    ge_note_mip_draw();
    ge_note_scanout_draw();
    if (sr_perf_enabled) sr_perf_note_render(ge.fbp, 1u);

    if (type == 0) {
        draw_point_vtx(a, 0);
    } else if (type == 1 || type == 2) {
        draw_line_vtx(a, b, 0);
    } else if (type == 6) {
        fill_sprite_and_wings(a, b, 0);
    } else {
        /* Same submission-order culling as the through-mode PRIM path (draw_prim). */
        Vtx ta = *a, tb = *b;
        if (ge.cull_enable && !ge.clear && (((ge.cull & 1u) == 0u) ^ flip)) {
            Vtx t = ta; ta = tb; tb = t;
        }
        raster_tri_and_wings(&ta, &tb, c, 0);
    }

    ge.tex_enable = old_tex;
    ge.cull_enable = old_cull;
    ge.cull = old_cull_face;
    ge.fog_enable = old_fog;
    ge.dither_enable = old_dither;
    ge.shade_gouraud = old_gouraud;
    g_frame_prims++;
    if (type == 6) g_ge_list_through_sprites++;
}

/* VAP: build the latched vertex and assemble it into the current stream. Returns the
 * number of primitives it completed (0 or 1). */
static int ge_imm_vertex(uint32_t data) {
    const int prim = (int)((data >> 8) & 7u);

    if (prim != 7) {
        s_imm_prim = prim;
        s_imm_flags = data & 0x00FFF800u;
        s_imm_n = 0;
        g_ge_list_through_cmds++;
    } else if (s_imm_prim < 0) {
        static int warned;
        if (!warned++)
            fprintf(stderr, "GE immediate vertex: keep-previous primitive has no previous stream\n");
        return 0;
    }

    Vtx v;
    const uint32_t vx = s_ge_command[GE_VSCX] & 0xFFFFu;
    const uint32_t vy = s_ge_command[GE_VSCY] & 0xFFFFu;
    if ((ge.vtype & 0x00800000u) != 0u) {
        /* Through mode: the coordinate is relative to the 2048-pixel screen origin. */
        v.x = ((int)vx - 0x8000) / 16.0f;
        v.y = ((int)vy - 0x8000) / 16.0f;
    } else {
        v.x = ((int)vx - (int)(ge.offsetx & 0xFFFFu)) / 16.0f;
        v.y = ((int)vy - (int)(ge.offsety & 0xFFFFu)) / 16.0f;
    }
    v.z = (float)(s_ge_command[GE_VSCZ] & 0xFFFFu);
    v.rw = 1.0f;
    v.proj = 0; v.rq = 1.0f;
    /* VTCS/VTCT are normalized coordinates; the through-mode raster path takes texels,
     * so scale by the level-0 size as PPSSPP's DispatchSubmitImm does. */
    v.u = decode_float24(s_ge_command[GE_VTCS]) * (float)ge.tex_w;
    v.v = decode_float24(s_ge_command[GE_VTCT]) * (float)ge.tex_h;
    v.fog = (float)(s_ge_command[GE_VFC] & 0xFFu) / 255.0f;
    v.r = (int)(s_ge_command[GE_VCV] & 0xFFu);
    v.g = (int)((s_ge_command[GE_VCV] >> 8) & 0xFFu);
    v.b = (int)((s_ge_command[GE_VCV] >> 16) & 0xFFu);
    v.a = (int)(data & 0xFFu);
    v.highlight = 0u;
    g_ge_list_through_vertices++;

    const unsigned n = s_imm_n++;
    switch (s_imm_prim) {
        case 0:                                   /* points */
            ge_imm_draw(0, &v, NULL, NULL, 0);
            return 1;
        case 1: case 6:                           /* lines, sprites: pairs */
            if ((n & 1u) == 0u) { s_imm_win[0] = v; return 0; }
            ge_imm_draw(s_imm_prim, &s_imm_win[0], &v, NULL, 0);
            return 1;
        case 2:                                   /* line strip */
            if (n == 0u) { s_imm_win[0] = v; return 0; }
            ge_imm_draw(2, &s_imm_win[0], &v, NULL, 0);
            s_imm_win[0] = v;
            return 1;
        case 3:                                   /* triangles: triples */
            if (n % 3u != 2u) { s_imm_win[n % 3u] = v; return 0; }
            ge_imm_draw(3, &s_imm_win[0], &s_imm_win[1], &v, 0);
            return 1;
        case 4:                                   /* triangle strip */
            if (n < 2u) { s_imm_win[n] = v; return 0; }
            ge_imm_draw(4, &s_imm_win[0], &s_imm_win[1], &v, (int)(n & 1u));
            s_imm_win[0] = s_imm_win[1];
            s_imm_win[1] = v;
            return 1;
        case 5:                                   /* triangle fan: [0] hub, [1] previous */
            if (n < 2u) { s_imm_win[n] = v; return 0; }
            ge_imm_draw(5, &s_imm_win[0], &s_imm_win[1], &v, 0);
            s_imm_win[1] = v;
            return 1;
        default:
            return 0;
    }
}

/* Unconditional framebuffer snapshot (no "best frame" gating) for SR_FBSNAP. */
static void ge_snapshot_plain(const char *path) {
    uint32_t fb = ge_fb_addr(), stride = ge.fbw ? ge.fbw : 512;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n480 272\n255\n");
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) {
            int r, g, b, a;
            if ((ge.fbfmt & 3) == 3) unpack_color(MEM_R32(fb + (uint32_t)(y*(int)stride + x)*4), 3, &r, &g, &b, &a);
            else                     unpack_color(MEM_R16(fb + (uint32_t)(y*(int)stride + x)*2), ge.fbfmt & 3, &r, &g, &b, &a);
            unsigned char px[3] = { (unsigned char)r, (unsigned char)g, (unsigned char)b };
            fwrite(px, 1, 3, f);
        }
    fclose(f);
}

/* Snapshot the current GE target framebuffer to a PPM. */
#ifdef SR_LITE_COMPACT_MEMORY
typedef unsigned char GeSnapshotRow[480][3];
static void ge_snapshot_write(const char *path, GeSnapshotRow *img)
#else
static void ge_snapshot(const char *path)
#endif
{
    uint32_t fb=ge_fb_addr(), stride=ge.fbw?ge.fbw:512;
#ifndef SR_LITE_COMPACT_MEMORY
    unsigned char img[272][480][3];
#endif
    long nb=0;
    for (int y=0; y<272; y++) for (int x=0; x<480; x++) {
        int r,g,b,a;
        if ((ge.fbfmt&3)==3) unpack_color(MEM_R32(fb+(uint32_t)(y*(int)stride+x)*4),3,&r,&g,&b,&a);
        else                 unpack_color(MEM_R16(fb+(uint32_t)(y*(int)stride+x)*2),ge.fbfmt&3,&r,&g,&b,&a);
        img[y][x][0]=(unsigned char)r; img[y][x][1]=(unsigned char)g; img[y][x][2]=(unsigned char)b;
        if (r|g|b) nb++;
    }
    static long best=-1; if (nb<=best) return; best=nb;
    FILE *f=fopen(path,"wb"); if(!f) return;
    fprintf(f,"P6\n480 272\n255\n"); fwrite(img,1,272u*sizeof img[0],f); fclose(f);
}

#ifdef SR_LITE_COMPACT_MEMORY
static void ge_snapshot(const char *path) {
    /* This optional capture can run on a guest coroutine. Its RGB image is
     * larger than the complete stack guard; keep it off the native stack. */
    GeSnapshotRow *img = malloc(272u * sizeof *img);
    if (!img) {
        fprintf(stderr, "LITE_GE_SNAPSHOT_ALLOCATION_FAILED: %s\n", path);
        return;
    }
    ge_snapshot_write(path, img);
    free(img);
}
#endif

static const char *ge_cmd_name(uint32_t cmd) {
    switch (cmd) {
        case 0x05: return "BEZIER";           case 0x06: return "SPLINE";
        case 0x07: return "BOUNDINGBOX";
        case 0x2A: return "BONEMATRIXNUMBER"; case 0x2B: return "BONEMATRIXDATA";
        case 0x40: return "TGENMATRIXNUMBER"; case 0x41: return "TGENMATRIXDATA";
        case 0xB2: return "TRANSFERSRC";      case 0xB3: return "TRANSFERSRCW";
        case 0xB4: return "TRANSFERDST";      case 0xB5: return "TRANSFERDSTW";
        case 0xD8: return "COLORTEST";        case 0xD9: return "COLORREF";
        case 0xDA: return "COLORTESTMASK";    case 0xE6: return "LOGICOP";
        case 0xEA: return "TRANSFERSTART";    case 0xEB: return "TRANSFERSRCPOS";
        case 0xEC: return "TRANSFERDSTPOS";   case 0xEE: return "TRANSFERSIZE";
        case 0xF0: return "VSCX";             case 0xF1: return "VSCY";
        case 0xF2: return "VSCZ";             case 0xF3: return "VTCS";
        case 0xF4: return "VTCT";             case 0xF5: return "VTCQ";
        case 0xF6: return "VCV";              case 0xF7: return "VAP";
        case 0xF8: return "VFC";              case 0xF9: return "VSCV";
        default: return NULL;
    }
}

unsigned long g_ge_unhandled_mask[8];
static void ge_note_unhandled_cmd(uint32_t cmd, uint32_t op) {
    static int on=-1;
    if (on<0) { const char *e=getenv("SR_GEUNK"); on=(e&&e[0]=='0')?0:1; }
    cmd &= 0xFF;
    unsigned long bit = 1ul << (cmd & 31);
    if (g_ge_unhandled_mask[cmd>>5] & bit) return;
    g_ge_unhandled_mask[cmd>>5] |= bit;
    if (on) {
        const char *nm=ge_cmd_name(cmd);
        fprintf(stderr,"GE: unhandled command 0x%02" PRIx32 " (%s) data=0x%06" PRIx32 " [reported once]\n",
                cmd, nm?nm:"unknown", op&0xFFFFFFu);
    }
}

unsigned long g_ge_list_sig=0, g_ge_prim_count=0;
/* The 16-bit argument of the FINISH command the last list ran (sceGuFinishId's id). The GE
 * hands it to the finish callback as that callback's id, as it hands a SIGNAL's to the signal
 * callback (PSP-GE-TIMING-001 c4: id 0x5a5 for SIGNAL 0x5a5). 0 when no FINISH ran. */
static uint32_t s_ge_finish_id;
uint32_t ge_last_finish_id(void) { return s_ge_finish_id; }
/* Per-list write accounting for SR_GEWATCH: shows whether a list that cleared a buffer
 * also drew non-black content into it, and which buffer it targeted. */
unsigned long g_list_writes=0, g_list_nonblack=0, g_list_clearpx=0;
static uint32_t ge_run_list_inner(uint32_t addr, int resume);
static atomic_int_least32_t *s_ge_run_stop;   /* ge_run_list_until's flag, for one run */
static int s_ge_run_stopped;

uint32_t ge_run_list_until(uint32_t addr, int resume, atomic_int_least32_t *stop, int *stopped) {
    s_ge_run_stop = stop;
    s_ge_run_stopped = 0;
    uint32_t next = ge_run_list(addr, resume);
    s_ge_run_stop = NULL;
    *stopped = s_ge_run_stopped;
    return next;
}

uint32_t ge_run_list(uint32_t addr, int resume) {
    s_ge_run_serial++;
    uint64_t perf_started = sr_perf_now_ns();
    if (!resume) s_ge_finish_id = 0u;   /* a new list has run no FINISH yet */
    ge_cpu_profile_configure();
#ifdef SR_GE_FRONTEND_PROFILE
    int frontend_profile_active = sr_perf_enabled && s_cpu_profile;
    uint64_t frontend_command_ns_before = 0;
    uint64_t frontend_command_calls_before = 0;
    uint64_t frontend_draw_setup_ns_before = 0;
    uint64_t frontend_draw_setup_calls_before = 0;
    uint64_t frontend_draw_setup_eligible_before = 0;
    uint64_t frontend_phase_ns_before[GE_PRIM_PROFILE_PHASE_COUNT] = {0};
    uint64_t frontend_phase_calls_before[GE_PRIM_PROFILE_PHASE_COUNT] = {0};
    uint64_t frontend_phase_eligible_before[GE_PRIM_PROFILE_PHASE_COUNT] = {0};
    uint64_t frontend_assembly_eligible_before = 0;
    uint64_t frontend_total_ns_before = 0;
    uint64_t frontend_total_calls_before = 0;
    uint64_t frontend_total_eligible_before = 0;
    uint64_t frontend_control_ns_before = 0;
    uint64_t frontend_control_calls_before = 0;
    if (frontend_profile_active) {
        frontend_command_ns_before = s_cpu_profile_stats.phase[GE_CPU_COMMAND_DISPATCH].ns;
        frontend_command_calls_before = s_cpu_profile_stats.phase[GE_CPU_COMMAND_DISPATCH].calls;
        if (s_primitive_profile) {
            frontend_draw_setup_ns_before = s_cpu_profile_stats.primitive_profile_draw_setup.ns;
            frontend_draw_setup_calls_before = s_cpu_profile_stats.primitive_profile_draw_setup.calls;
            frontend_draw_setup_eligible_before = s_cpu_profile_stats.primitive_profile_draw_setup_eligible;
            for (unsigned i = 0; i < GE_PRIM_PROFILE_PHASE_COUNT; i++) {
                frontend_phase_ns_before[i] = s_cpu_profile_stats.primitive_profile_phase[i].ns;
                frontend_phase_calls_before[i] = s_cpu_profile_stats.primitive_profile_phase[i].calls;
                frontend_phase_eligible_before[i] = s_cpu_profile_stats.primitive_profile_eligible[i];
            }
            frontend_assembly_eligible_before =
                s_cpu_profile_stats.primitive_profile_assembly_eligible;
            frontend_total_ns_before = s_cpu_profile_stats.primitive_profile_sampled_total.ns;
            frontend_total_calls_before = s_cpu_profile_stats.primitive_profile_sampled_total.calls;
            frontend_total_eligible_before = s_cpu_profile_stats.primitive_profile_triangle_candidates;
            frontend_control_ns_before = s_cpu_profile_stats.primitive_profile_empty_control.ns;
            frontend_control_calls_before = s_cpu_profile_stats.primitive_profile_empty_control.calls;
        }
    }
#endif
    uint64_t transform_before = 0;
    uint64_t primitive_before = 0;
    uint64_t nested_before = 0;
    if (s_cpu_profile) {
        if (sr_perf_enabled) {
            transform_before = s_cpu_profile_stats.primitive_profile_phase[GE_PRIM_PROFILE_TRANSFORM].ns;
            primitive_before = s_cpu_profile_stats.phase[GE_CPU_PRIMITIVE].ns;
        }
        nested_before = s_cpu_profile_stats.phase[GE_CPU_PRIMITIVE].ns +
                        s_cpu_profile_stats.phase[GE_CPU_BLOCK_TRANSFER].ns +
                        s_cpu_profile_stats.phase[GE_CPU_CLUT_LOAD].ns +
                        s_cpu_profile_stats.phase[GE_CPU_FLUSH].ns;
    }
    uint64_t profile_started = ge_cpu_profile_begin();
    unsigned long t0 = wall_ms();
    /* The phase names what the runtime thread is doing, so the GE thread leaves it alone. */
    const int rt_phase_saved = s_ge_thread_current ? 0 : sr_rt_phase;
    if (!s_ge_thread_current) sr_rt_phase = SR_RT_PHASE_GE;
    uint32_t next_addr = ge_run_list_inner(addr, resume);
    if (g_ge_capture_active) ge_capture_note_run_end(next_addr, g_ge_list_commands);
    ge_ram_target_release();   /* guest code runs next, and its RAM accesses call no hook */
    if (!s_ge_thread_current) sr_rt_phase = rt_phase_saved;
    if (perf_started) sr_perf_ge_cpu(perf_started);
    if (sr_perf_enabled && s_cpu_profile) {
        uint64_t transform_after = s_cpu_profile_stats.primitive_profile_phase[GE_PRIM_PROFILE_TRANSFORM].ns;
        uint64_t primitive_after = s_cpu_profile_stats.phase[GE_CPU_PRIMITIVE].ns;
        uint64_t transform_delta = transform_after > transform_before
                                       ? transform_after - transform_before : 0;
        uint64_t primitive_delta = primitive_after > primitive_before
                                       ? primitive_after - primitive_before : 0;
        sr_perf_ge_cpu_phase(transform_delta, primitive_delta);
    }
    s_ge_ms_acc += wall_ms() - t0;
    if (s_cpu_profile) {
        uint64_t total = SR_HOST_CLOCK() - profile_started;
        uint64_t nested_after = 0;
        nested_after = s_cpu_profile_stats.phase[GE_CPU_PRIMITIVE].ns +
                       s_cpu_profile_stats.phase[GE_CPU_BLOCK_TRANSFER].ns +
                       s_cpu_profile_stats.phase[GE_CPU_CLUT_LOAD].ns +
                       s_cpu_profile_stats.phase[GE_CPU_FLUSH].ns;
        uint64_t nested = nested_after - nested_before;
        s_cpu_profile_stats.phase[GE_CPU_LIST_TOTAL].calls++;
        s_cpu_profile_stats.phase[GE_CPU_LIST_TOTAL].ns += total;
        s_cpu_profile_stats.phase[GE_CPU_COMMAND_DISPATCH].calls++;
        s_cpu_profile_stats.phase[GE_CPU_COMMAND_DISPATCH].ns += total > nested ? total - nested : 0;
    }
#ifdef SR_GE_FRONTEND_PROFILE
    if (frontend_profile_active) {
        uint64_t command_ns = s_cpu_profile_stats.phase[GE_CPU_COMMAND_DISPATCH].ns -
                              frontend_command_ns_before;
        uint64_t command_calls = s_cpu_profile_stats.phase[GE_CPU_COMMAND_DISPATCH].calls -
                                 frontend_command_calls_before;
        sr_perf_ge_frontend_profile_config(
            s_primitive_profile ? s_cpu_profile_stats.primitive_profile_stride : 0,
            s_primitive_profile && s_cpu_profile_stats.primitive_profile_calibration_enabled);
        sr_perf_ge_frontend_profile(SR_PERF_GE_FRONTEND_COMMAND_DISPATCH,
                                    command_ns, command_calls, command_calls);
        if (s_primitive_profile) {
            GeCpuPhaseStats *draw_setup = &s_cpu_profile_stats.primitive_profile_draw_setup;
            sr_perf_ge_frontend_profile(
                SR_PERF_GE_FRONTEND_DRAW_SETUP,
                draw_setup->ns - frontend_draw_setup_ns_before,
                draw_setup->calls - frontend_draw_setup_calls_before,
                s_cpu_profile_stats.primitive_profile_draw_setup_eligible -
                    frontend_draw_setup_eligible_before);
            for (unsigned i = 0; i < GE_PRIM_PROFILE_PHASE_COUNT; i++) {
                GeCpuPhaseStats *phase = &s_cpu_profile_stats.primitive_profile_phase[i];
                uint64_t eligible = i == GE_PRIM_PROFILE_ASSEMBLY
                    ? s_cpu_profile_stats.primitive_profile_assembly_eligible -
                          frontend_assembly_eligible_before
                    : s_cpu_profile_stats.primitive_profile_eligible[i] -
                          frontend_phase_eligible_before[i];
                sr_perf_ge_frontend_profile(
                    (SrPerfGeFrontendStage)(SR_PERF_GE_FRONTEND_VERTEX_FETCH_DECODE + i),
                    phase->ns - frontend_phase_ns_before[i],
                    phase->calls - frontend_phase_calls_before[i],
                    eligible);
            }
            GeCpuPhaseStats *triangle_total = &s_cpu_profile_stats.primitive_profile_sampled_total;
            sr_perf_ge_frontend_profile(
                SR_PERF_GE_FRONTEND_TRIANGLE_TOTAL,
                triangle_total->ns - frontend_total_ns_before,
                triangle_total->calls - frontend_total_calls_before,
                s_cpu_profile_stats.primitive_profile_triangle_candidates -
                    frontend_total_eligible_before);
            GeCpuPhaseStats *control = &s_cpu_profile_stats.primitive_profile_empty_control;
            sr_perf_ge_frontend_profile(
                SR_PERF_GE_FRONTEND_EMPTY_CONTROL,
                control->ns - frontend_control_ns_before,
                control->calls - frontend_control_calls_before, 0);
        }
    }
#endif
    return next_addr;
}

/* Does [addr, addr + size) touch a swizzled VRAM view (0x04200000 or 0x04600000) at all? Unlike
 * sr_guest_span_hits_swizzled_vram_mirror, which asks whether one host pointer covers the span,
 * a span inside one swizzle block of a view counts. */
static int ge_span_touches_swizzled_view(uint32_t addr, uint32_t size) {
    const uint64_t first = SR_PHYS(addr), end = first + (uint64_t)size;
    return size != 0u && ((first < 0x04400000ull && end > 0x04200000ull) ||
                          (first < 0x04800000ull && end > 0x04600000ull));
}

/* A block-transfer rectangle: checked arithmetic and a whole span inside the guest arena. A
 * span through a swizzled VRAM mirror is accepted; ge_transfer_row_any_view copies its rows. */
static int ge_transfer_rect(uint32_t base, uint32_t x, uint32_t y, uint32_t stride, uint32_t w,
                            uint32_t h, uint32_t bpp, SrGuestRectSpan *out) {
    return sr_guest_rect_geometry(base, x, y, stride, w, h, bpp, out) &&
           sr_guest_span_writable_any_view(out->first, out->total_bytes);
}

/* One block-transfer row whose source or destination runs through a swizzled VRAM mirror (the
 * 0x04200000 and 0x04600000 views, #3474). One host pointer cannot cover it, so the row is staged
 * whole (the plain path's per-row memmove contract) and copied in pieces by sr_guest_copy_in and
 * sr_guest_copy_out: each byte is read and written at the physical VRAM byte a scalar load or
 * store to its guest address uses. That mapping is the CPU view PSP-VRAM-MIRROR-001 measured on a
 * PSP-3000, which the texture decode already applies to GE reads through these views (#1049).
 * PSP-MEMEDGE-001 (captured, not acceptance-eligible) saw a DMA source read past 0x04200000
 * complete, neither refused nor cut short. PSP-GE-XFER-MIRROR-001 (#3578) measured the GE's own
 * transfers on a PSP-3000: 32-bit rectangles through the 0x04200000 and 0x04600000 views, and ones
 * crossing 0x04200000 or 0x04400000, read and wrote every word at the CPU place of its guest
 * address, with nothing wrapped to 0x04000000, in both directions. A row is at most 1024 pixels
 * of 4 bytes. */
static int ge_transfer_row_any_view(uint32_t dofs, uint32_t so, uint32_t bytes) {
    uint8_t row[1024u * 4u];
    if (bytes > sizeof row || !sr_guest_copy_in(row, so, bytes)) return 0;
    ge_capture_note_memory(so, bytes);
    if (g_ge_capture_active) ge_capture_note_write(dofs, row, bytes);
    if (g_sr_heap_watch) sr_heap_note_bulk_write(dofs, bytes, 0u);
    s_ge_capture_own_store = 1;
    const int ok = sr_guest_copy_out(dofs, row, bytes);
    s_ge_capture_own_store = 0;
    if (__builtin_expect(s_twin_mode > 0, 0) && !s_gpu) ge_twin_clear_any_view(dofs, bytes);
    return ok;
}

/* GE block transfer (the "memcpy engine"): rectangle copy between guest buffers, used for
 * framebuffer effects (pause capture, blur, scene transitions). Decode masks follow PPSSPP
 * GPUState.h. With a GPU backend the source may live in a GPU image — flush("xfersrc")
 * reads overlapping targets back to guest VRAM first — and the destination may be
 * GPU-cached, so the written range is dirty-notified afterwards. */
static void ge_block_transfer(uint32_t startdata) {
    uint32_t srcBase = (ge.xf_src & 0xFFFFF0u) | ((ge.xf_srcw & 0xFF0000u) << 8);
    uint32_t dstBase = (ge.xf_dst & 0xFFFFF0u) | ((ge.xf_dstw & 0xFF0000u) << 8);
    uint32_t srcStride = ge.xf_srcw & 0x7F8u; if (srcStride > 0x400) srcStride = 0;
    uint32_t dstStride = ge.xf_dstw & 0x7F8u; if (dstStride > 0x400) dstStride = 0;
    uint32_t srcX = ge.xf_spos & 0x3FFu, srcY = (ge.xf_spos >> 10) & 0x3FFu;
    uint32_t dstX = ge.xf_dpos & 0x3FFu, dstY = (ge.xf_dpos >> 10) & 0x3FFu;
    uint32_t w = (ge.xf_size & 0x3FFu) + 1, h = ((ge.xf_size >> 10) & 0x3FFu) + 1;
    uint32_t bpp = (startdata & 1) ? 4 : 2;
    /* A stride of 0, or one past 0x400 (forced to 0 above), has no rectangle to copy. What a
     * PSP does with it is unmeasured, so the blit is skipped and named, as an invalid
     * rectangle is below. */
    if (!srcStride || !dstStride) {
        fprintf(stderr,
                "ge_block_transfer: unmeasured stride srcw=0x%08" PRIx32 " dstw=0x%08" PRIx32
                " (a stride of 0 or past 0x400 is not measured on a PSP), skipping blit\n",
                ge.xf_srcw, ge.xf_dstw);
        return;
    }

    /* Validate both complete pitched rectangles before any backend flush, capture,
     * heap-watch, guest write, or dirty notification.  GE permits width to be greater
     * than stride, so the generic rectangle contract deliberately allows overlapping
     * rows; it only proves checked arithmetic and complete arena containment. */
    SrGuestRectSpan src, dst;
    if (!ge_transfer_rect(srcBase, srcX, srcY, srcStride, w, h, bpp, &src) ||
        !ge_transfer_rect(dstBase, dstX, dstY, dstStride, w, h, bpp, &dst)) {
        fprintf(stderr,
                "ge_block_transfer: invalid rectangle src=0x%08" PRIx32 "/%" PRIu32 "+(%" PRIu32 ",%" PRIu32 ") "
                "dst=0x%08" PRIx32 "/%" PRIu32 "+(%" PRIu32 ",%" PRIu32 ") size=%" PRIu32 "x%" PRIu32 " bpp=%" PRIu32 ", skipping blit\n",
                srcBase, srcStride, srcX, srcY, dstBase, dstStride, dstX, dstY,
                w, h, bpp);
        return;
    }
    ge_note_scanout_cpu_write(dst.first, dst.total_bytes);
    if (sr_perf_enabled) sr_perf_note_render(dst.first, dst.total_bytes);
    if (s_ge_timing_model) ge_time_transfer(srcBase, (uint64_t)w * h * bpp);
    if (s_texcache_vram) texcache_written(SR_PHYS(dstBase), dst.row_pitch, bpp, dstX, dstY, dstX + w, dstY + h);
    /* The GPU-side blit addresses its images by the offset within the 2 MiB of VRAM, which is not
     * where a swizzled view puts the bytes: a transfer that touches one, even inside one swizzle
     * block, takes the copy below. */
    const int any_view = ge_span_touches_swizzled_view(src.first, src.total_bytes) ||
                         ge_span_touches_swizzled_view(dst.first, dst.total_bytes);
    if (!any_view && s_gpu && s_gpu->xfer && s_gpu->xfer(startdata)) return;   /* GPU-side blit */
    if (s_gpu && s_gpu->flush) s_gpu->flush("xfersrc");
    ge_ram_target_release();   /* the copy below reads and writes host bytes */
    for (uint32_t y = 0; y < h; y++) {
        uint32_t so = src.first + y * src.row_pitch;
        uint32_t dofs = dst.first + y * dst.row_pitch;
        if (any_view && (sr_guest_span_hits_swizzled_vram_mirror(so, src.row_bytes) ||
                         sr_guest_span_hits_swizzled_vram_mirror(dofs, dst.row_bytes))) {
            if (!ge_transfer_row_any_view(dofs, so, src.row_bytes)) return;
            continue;
        }
        if (!sr_guest_span_readable_current(so, src.row_bytes)) return;
        ge_capture_note_memory(so, src.row_bytes);
        if (g_ge_capture_active) ge_capture_note_write(dofs, SR_HOST(so), src.row_bytes);
        if (g_sr_heap_watch) sr_heap_note_bulk_write(dofs, dst.row_bytes, 0u);
        s_ge_capture_own_store = 1;
        sr_guest_vram_write_prepare_bytes(dofs, dst.row_bytes);
        memmove(SR_HOST(dofs), SR_HOST(so), src.row_bytes);
        sr_guest_vram_write_commit_bytes(dofs, dst.row_bytes);
        s_ge_capture_own_store = 0;
        if (__builtin_expect(s_twin_mode > 0, 0) && !s_gpu) ge_twin_copy_row(dofs, so, src.row_bytes);
    }
}

/* Register-write commands: framebuffer, depth, fragment-test and blend toggles, dither and patch state. Returns 0 when `cmd` is not one of them. */
static int ge_cmd_pipeline_state(uint32_t cmd, uint32_t data, uint32_t addr) {
    switch (cmd) {
        case GE_VADDR:    ge.vaddr=ge_rel_addr(data); break;
        case GE_IADDR:    ge.iaddr=ge_rel_addr(data); break;
        case GE_BASE:     ge.base=data; break;
        case GE_OFFSETADDR: ge.offset=data<<8; break;
        case GE_ORIGIN:   ge.offset=addr-4; break;
        case GE_VERTEXTYPE: ge.vtype=data; break;

        case GE_FRAMEBUFPTR:   ge.fbp=ge_normalize_vram_target((ge.fbp&0xFF000000)|data);
            if (s_gelog>0) fprintf(stderr,"GE FRAMEBUFPTR data=0x%06" PRIx32 " -> fbp=0x%08" PRIx32 "\n",data,ge.fbp);
            break;
        case GE_FRAMEBUFWIDTH: ge.fbw=data&0xFFFF; ge.fbp=ge_normalize_vram_target((ge.fbp&0x00FFFFFF)|((data&0xFF0000)<<8));
            if (s_gelog>0) fprintf(stderr,"GE FRAMEBUFWIDTH data=0x%06" PRIx32 " -> fbw=%" PRIu32 " fbp=0x%08" PRIx32 "\n",data,ge.fbw,ge.fbp);
            break;
        case GE_FRAMEBUFPIXFORMAT: ge.fbfmt=data&3; break;

        case GE_ZBUFPTR:   ge.zbp=ge_normalize_vram_target((ge.zbp&0xFF000000)|data); break;
        case GE_ZBUFWIDTH: ge.zbw=data&0xFFFF; ge.zbp=ge_normalize_vram_target((ge.zbp&0x00FFFFFF)|((data&0xFF0000)<<8)); break;

        case GE_REGION1:  ge.region_start = data & 0xFFFFFu; break;
        case GE_REGION2:  ge_bound_drawing(s_scissor_end, data); break;

        case GE_SCISSOR1: ge.scis_x1=data&0x3FF; ge.scis_y1=(data>>10)&0x3FF; break;
        case GE_SCISSOR2: ge_bound_drawing(data, s_region_end); break;

        /* ---- Depth / cull state ---- */
        case GE_ZTESTENABLE:   ge.ztest_enable  = data & 1; break;
        case GE_ZWRITEDISABLE: ge.zwrite_disable= data & 1; break;
        case GE_ZTEST:         ge.ztest         = data & 7; break;
        case GE_MINZ:          ge.minz          = data & 0xFFFF; break;
        case GE_MAXZ:          ge.maxz          = data & 0xFFFF; break;
        case GE_CULLFACEENABLE:ge.cull_enable   = data & 1; break;
        case GE_CULL:          ge.cull          = data & 1; break;
        case GE_CLIPENABLE:    ge.depth_clip = data & 1; break;

        /* ---- Fragment test / blend toggles ---- */
        case GE_ALPHATESTENABLE: ge.atest_enable = data & 1; break;
        case GE_ALPHATEST:       ge.atest        = data; break;
        case GE_ALPHABLENDENABLE: ge.blend_enable=data&1; break;
        case GE_FOGENABLE:  ge.fog_enable = data & 1; break;
        case GE_FOG1:       ge.fog_end   = decode_float24(data); break;
        case GE_FOG2:       ge.fog_slope = decode_float24(data); break;
        case GE_FOGCOLOR:   ge.fog_color = data; break;
        case GE_DITHERENABLE: ge.dither_enable = data & 1; break;
        case GE_DITH0: case GE_DITH1: case GE_DITH2: case GE_DITH3: {
            /* One row of the 4x4 dither matrix: 4 signed 4-bit values. */
            int row = (int)(cmd - GE_DITH0);
            for (int i = 0; i < 4; i++) {
                int v = (int)((data >> (i*4)) & 0xF);
                ge.dith[row][i] = (int8_t)(v >= 8 ? v - 16 : v);
            }
            break;
        }
        case GE_MASKRGB:   ge.mask_rgb   = data; break;
        case GE_MASKALPHA: ge.mask_alpha = (int)(data & 0xFF); break;
        case GE_STENCILTESTENABLE: ge.stencil_enable=data&1; break;
        case GE_STENCILTEST:       ge.stencil_test=data; break;
        case GE_STENCILOP:         ge.stencil_op=data; break;
        case GE_COLORTESTENABLE:   ge.color_test_enable=data&1; break;
        case GE_COLORTEST:         ge.color_test=data&3; break;
        case GE_COLORREF:          ge.color_ref=data&0x00FFFFFFu; break;
        case GE_COLORTESTMASK:     ge.color_test_mask=data&0x00FFFFFFu; break;
        case GE_LOGICOPENABLE:     ge.logic_op_enable=data&1; break;
        case GE_LOGICOP:           ge.logic_op=data&15; break;
        case GE_ANTIALIASENABLE: ge.line_aa=data&1; break;
        case GE_PATCHCULLENABLE: ge.patch_cull_enable=data&1; break;
        case GE_PATCHDIVISION:   ge.patch_division=data; break;
        case GE_PATCHPRIMITIVE:  ge.patch_primitive=data&3; break;
        case GE_PATCHFACING:     ge.patch_facing=data&1; break;
    default: return 0;
    }
    return 1;
}

/* The step after a matrix DATA word. The cursor counts the discarded words past a matrix's end too
 * (the traces print it) and stops at INT_MAX, so it is never negative: DATA checks only the upper
 * bound before it writes. */
static void matrix_cursor_advance(int *cursor) {
    if (*cursor < INT_MAX) ++*cursor;
}

/* Bone uploads dominate the synthetic list. Dispatch their data words directly. */
static inline void ge_bone_data(uint32_t data) {
    if (s_stat_on > 0) s_stat.bonew++;
    if (ge.bone_num < 96) {
        float bone_f = decode_float24(data);
        ge.bone[ge.bone_num] = bone_f;
        if (s_tr_enabled > 0) s_tr_bone_w[ge.bone_num] = bone_f;
    } else if (s_tr_enabled > 0) {
        s_tr_bone_drop++;
    }
    matrix_cursor_advance(&ge.bone_num);
}

/* Register-write commands: matrix uploads, viewport and offset. Returns 0 when `cmd` is not one of them. */
static int ge_cmd_matrices_viewport(uint32_t cmd, uint32_t data) {
    switch (cmd) {
        /* ---- Matrix capture ----
         * *MATRIXNUMBER sets the write cursor; *MATRIXDATA writes one float24 and advances.
         * World/View are 4×3 (12 elements), Proj is 4×4 (16 elements). */
        /* Bone matrices: 8 4x3 matrices in one 96-float array; NUMBER takes data&0x7F
         * (a raw cursor, can point past the end), DATA writes land only while < 96
         * (PPSSPP SoftGpu.cpp). The hangar aircraft is drawn part-by-part with one
         * rigid bone per part and single-weight vertices. */
        case 0x2A: ge.bone_num = (int)(data & 0x7F); break;    /* BONEMATRIXNUMBER */
        case GE_MORPHWEIGHT0+0: case GE_MORPHWEIGHT0+1:
        case GE_MORPHWEIGHT0+2: case GE_MORPHWEIGHT0+3:
        case GE_MORPHWEIGHT0+4: case GE_MORPHWEIGHT0+5:
        case GE_MORPHWEIGHT0+6: case GE_MORPHWEIGHT0+7:
            ge.morph_weight[cmd-GE_MORPHWEIGHT0]=decode_float24(data);
            break;
        /* Hardware semantics (PPSSPP SoftGpu.cpp): NUMBER takes the low 4 bits; DATA writes
         * advance the cursor unconditionally but only land while it is in range -- excess
         * words are DISCARDED, never wrapped. (The old wrap-to-0 let a 13th data word clobber
         * element 0: the hangar/briefing engine path uploads 13-word matrices and every one
         * of its world matrices was corrupted, throwing whole meshes behind the camera.) */
        case GE_WORLDMATRIXNUMBER: ge.world_num = (int)(data & 0xF); break;
        case GE_WORLDMATRIXDATA:
            s_stat.mw_world++;
            if (ge.world_num < 12) {
                float world_f = decode_float24(data);
                ge.world[ge.world_num] = world_f;
                if (s_tr_enabled > 0) s_tr_world_w[ge.world_num] = world_f;
            } else if (s_tr_enabled > 0) {
                s_tr_world_drop++;
            }
            matrix_cursor_advance(&ge.world_num);
            break;
        case GE_VIEWMATRIXNUMBER: ge.view_num = (int)(data & 0xF); break;
        case GE_VIEWMATRIXDATA:
            s_stat.mw_view++;
            trace_mtx_write("view", ge.view_num, data);
            if (ge.view_num < 12) {
                float view_f = decode_float24(data);
                ge.view[ge.view_num] = view_f;
                if (s_tr_enabled > 0) s_tr_view_w[ge.view_num] = view_f;
            } else if (s_tr_enabled > 0) {
                s_tr_view_drop++;
            }
            matrix_cursor_advance(&ge.view_num);
            break;
        case GE_PROJMATRIXNUMBER: ge.proj_num = (int)(data & 0xF); break;
        case GE_PROJMATRIXDATA:
            s_stat.mw_proj++;
            trace_mtx_write("proj", ge.proj_num, data);
            s_ge_proj_readback[(uint32_t)ge.proj_num & 15u] = data & 0xFFFFFFu;
            if (ge.proj_num < 16) {
                float proj_f = decode_float24(data);
                ge.proj[ge.proj_num] = proj_f;
                if (s_tr_enabled > 0) s_tr_proj_w[ge.proj_num] = proj_f;
            } else if (s_tr_enabled > 0) {
                s_tr_proj_drop++;
            }
            matrix_cursor_advance(&ge.proj_num);
            break;

        /* ---- Viewport / offset ---- */
        case GE_VIEWPORTXSCALE:  ge.viewport_raw[0]=data; break;
        case GE_VIEWPORTYSCALE:  ge.viewport_raw[1]=data; break;
        case GE_VIEWPORTZSCALE:  ge.viewport_raw[2]=data; break;
        case GE_VIEWPORTXCENTER: ge.viewport_raw[3]=data; break;
        case GE_VIEWPORTYCENTER: ge.viewport_raw[4]=data; break;
        case GE_VIEWPORTZCENTER: ge.viewport_raw[5]=data; break;
        case GE_OFFSETX:         ge.offsetx=data; break;
        case GE_OFFSETY:         ge.offsety=data; break;
    default: return 0;
    }
    return 1;
}

/* Register-write commands: shading, material and lighting. Returns 0 when `cmd` is not one of them. */
static int ge_cmd_lighting(uint32_t cmd, uint32_t data) {
    switch (cmd) {
        /* ---- Shading / material / lighting ---- */
        case GE_SHADEMODE:       ge.shade_gouraud = data & 1; break;
        case GE_REVERSENORMAL:   ge.reverse_normal = data & 1; break;
        case GE_MATERIALUPDATE:  ge.mat_update = data & 7; break;
        case GE_MATERIALEMISSIVE:ge.mat_emissive = data; break;
        case GE_MATERIALAMBIENT: ge.material=data; ge.material_set=1; break;
        /* A register of its own: it never becomes the ambient colour, which is also the colour
         * of an unlit vertex that has none (PSP-3000, #5669). */
        case GE_MATERIALDIFFUSE: ge.mat_diffuse = data; break;
        case GE_MATERIALSPECULAR:ge.mat_specular = data; break;
        case GE_MATERIALALPHA:   ge.material_alpha=data&0xFF; ge.material_alpha_set=1; break;
        case GE_MATERIALSPECULARCOEF: ge.spec_coef = decode_float24(data); break;
        case GE_AMBIENTCOLOR:    ge.amb_color = data; break;
        case GE_AMBIENTALPHA:    ge.amb_alpha = (int)(data & 0xFF); break;
        case GE_LIGHTMODE:       ge.light_mode = data & 1; break;
        case GE_LIGHTINGENABLE:  ge.lighting_enable = data & 1; break;
        case GE_LIGHTENABLE0+0: case GE_LIGHTENABLE0+1:
        case GE_LIGHTENABLE0+2: case GE_LIGHTENABLE0+3:
            ge.light_on[cmd-GE_LIGHTENABLE0] = data & 1; break;
        case GE_LIGHTTYPE0+0: case GE_LIGHTTYPE0+1:
        case GE_LIGHTTYPE0+2: case GE_LIGHTTYPE0+3:
            ge.light_type[cmd-GE_LIGHTTYPE0] = data; break;
        case GE_LX0+0:  case GE_LX0+1:  case GE_LX0+2:  case GE_LX0+3:
        case GE_LX0+4:  case GE_LX0+5:  case GE_LX0+6:  case GE_LX0+7:
        case GE_LX0+8:  case GE_LX0+9:  case GE_LX0+10: case GE_LX0+11: {
            int k=(int)(cmd-GE_LX0); ge.light_pos[k/3][k%3]=decode_float24(data); break;
        }
        case GE_LDX0+0: case GE_LDX0+1: case GE_LDX0+2: case GE_LDX0+3:
        case GE_LDX0+4: case GE_LDX0+5: case GE_LDX0+6: case GE_LDX0+7:
        case GE_LDX0+8: case GE_LDX0+9: case GE_LDX0+10:case GE_LDX0+11: {
            int k=(int)(cmd-GE_LDX0); ge.light_dir[k/3][k%3]=decode_float24(data); break;
        }
        case GE_LKA0+0: case GE_LKA0+1: case GE_LKA0+2: case GE_LKA0+3:
        case GE_LKA0+4: case GE_LKA0+5: case GE_LKA0+6: case GE_LKA0+7:
        case GE_LKA0+8: case GE_LKA0+9: case GE_LKA0+10:case GE_LKA0+11: {
            int k=(int)(cmd-GE_LKA0); ge.light_att[k/3][k%3]=decode_float24(data); break;
        }
        case GE_LKS0+0: case GE_LKS0+1: case GE_LKS0+2: case GE_LKS0+3:
            ge.light_spot_exp[cmd-GE_LKS0]=decode_float24(data); break;
        case GE_LKO0+0: case GE_LKO0+1: case GE_LKO0+2: case GE_LKO0+3:
            ge.light_spot_cut[cmd-GE_LKO0]=decode_float24(data); break;
        case GE_LAC0+0: case GE_LAC0+1: case GE_LAC0+2: case GE_LAC0+3:
        case GE_LAC0+4: case GE_LAC0+5: case GE_LAC0+6: case GE_LAC0+7:
        case GE_LAC0+8: case GE_LAC0+9: case GE_LAC0+10:case GE_LAC0+11: {
            int k=(int)(cmd-GE_LAC0), li=k/3;
            if      (k%3==0) ge.light_acol[li]=data;
            else if (k%3==1) ge.light_dcol[li]=data;
            else             ge.light_scol[li]=data;
            break;
        }
    default: return 0;
    }
    return 1;
}

/* Register-write commands: texture, CLUT and texture-coordinate generation. Returns 0 when `cmd` is not one of them. */
static int ge_cmd_texture(uint32_t cmd, uint32_t data) {
    switch (cmd) {
        /* ---- Texturing ---- */
        case GE_TEXTUREMAPENABLE: ge.tex_enable=data&1; break;
        case GE_TEXADDR0:     ge.tex_addr=(ge.tex_addr&0xFF000000)|(data&0x00FFFFFF); break;
        case GE_TEXBUFWIDTH0: ge.tex_bufw=data&0xFFFF; ge.tex_addr=(ge.tex_addr&0x00FFFFFF)|((data&0xFF0000)<<8); break;
        case GE_TEXSIZE0:  ge.tex_w=1<<(data&0xF); ge.tex_h=1<<((data>>8)&0xF); break;
        /* Mip levels 1-7, decoded exactly like level 0 (sceGuTexImage(level, ...)). */
        case GE_TEXADDR0+1: case GE_TEXADDR0+2: case GE_TEXADDR0+3: case GE_TEXADDR0+4:
        case GE_TEXADDR0+5: case GE_TEXADDR0+6: case GE_TEXADDR0+7: {
            uint32_t *level_addr = &ge.tex_mip_addr[cmd - GE_TEXADDR0 - 1u];
            *level_addr = (*level_addr & 0xFF000000u) | (data & 0x00FFFFFFu);
            break;
        }
        case GE_TEXBUFWIDTH0+1: case GE_TEXBUFWIDTH0+2: case GE_TEXBUFWIDTH0+3:
        case GE_TEXBUFWIDTH0+4: case GE_TEXBUFWIDTH0+5: case GE_TEXBUFWIDTH0+6:
        case GE_TEXBUFWIDTH0+7: {
            uint32_t level = cmd - GE_TEXBUFWIDTH0 - 1u;
            ge.tex_mip_bufw[level] = data & 0xFFFFu;
            ge.tex_mip_addr[level] = (ge.tex_mip_addr[level] & 0x00FFFFFFu) | ((data & 0xFF0000u) << 8);
            break;
        }
        case GE_TEXSIZE0+1: case GE_TEXSIZE0+2: case GE_TEXSIZE0+3: case GE_TEXSIZE0+4:
        case GE_TEXSIZE0+5: case GE_TEXSIZE0+6: case GE_TEXSIZE0+7:
            ge.tex_mip_wlog2[cmd - GE_TEXSIZE0 - 1u] = (uint8_t)(data & 0xFu);
            ge.tex_mip_hlog2[cmd - GE_TEXSIZE0 - 1u] = (uint8_t)((data >> 8) & 0xFu);
            break;
        /* sceGuTexMode: maxmips << 16 | multi-CLUT << 8 | swizzle. clut_index applies the
         * multi-CLUT bit to levels above 0 (#2031). */
        case GE_TEXMODE:
            ge.tex_swizzle = data & 1u;
            ge.tex_multi_clut = (data >> 8) & 1u;
            ge.tex_max_level = (data >> 16) & 7u;
            break;
        case GE_TEXFORMAT: ge.tex_fmt=data&0xF; break;
        case GE_TEXFILTER: ge.tex_filter=data; break;
        case GE_TEXWRAP:   ge.tex_wrap=data; break;
        case GE_TEXFUNC:   ge.tex_func=data; break;
        case GE_TEXENVCOLOR: ge.tex_env=data; break;
        case GE_TEXSCALEU:  ge.tex_scale_u=decode_float24(data); break;
        case GE_TEXSCALEV:  ge.tex_scale_v=decode_float24(data); break;
        case GE_TEXOFFSETU: ge.tex_off_u=decode_float24(data); break;
        case GE_TEXOFFSETV: ge.tex_off_v=decode_float24(data); break;
        case GE_TEXMAPMODE: ge.tex_map_mode=data; break;
        case GE_TEXSHADELS: ge.tex_shade_ls=data; break;
        case GE_TGENMATRIXNUMBER: ge.tgen_num = (int)(data & 0xF); break;
        case GE_TGENMATRIXDATA:
            if (ge.tgen_num < 12) ge.tgen[ge.tgen_num] = decode_float24(data);
            matrix_cursor_advance(&ge.tgen_num);
            break;
        /* sceGuTexLevelMode: mode | trunc(bias * 16) << 16, a signed 4.4 level bias. */
        case GE_TEXLEVEL:
            ge.tex_level_mode = data & 3u;
            ge.tex_lod_bias = (float)(int8_t)(uint8_t)(data >> 16) / 16.0f;
            break;
        case GE_TEXLODSLOPE: ge.tex_lod_slope = decode_float24(data); break;
        case GE_TEXFLUSH:                                 /* no texture cache to flush, but the counted and the timed one */
            if (s_ge_timing_model) ge_time_tex_flush();
            if (s_texcache_on) { texcache_flush(); s_texcache_n.flushes++; }
            break;
        case GE_TEXSYNC: break;
        case GE_LOADCLUT: {
            uint64_t profile_started = ge_cpu_profile_begin();
            /* Copy (data&0x3F) 32-byte blocks from clut_addr into internal CLUT RAM, like
             * the hardware (PPSSPP TextureCacheCommon::LoadClut). */
            uint32_t bytes = (data & 0x3F) * 32;
            if (bytes > sizeof(ge.clutram)) bytes = sizeof(ge.clutram);
            ge_clut_note_load(bytes);
            if (!sr_guest_span_readable(ge.clut_addr, bytes)) {
                fprintf(stderr, "GE_LOADCLUT: invalid source span addr=0x%08" PRIx32 " bytes=%" PRIu32 "\n",
                        ge.clut_addr, bytes);
                ge_cpu_profile_end(GE_CPU_CLUT_LOAD, profile_started);
                break;
            }
            /* A CLUT in VRAM may lie under pixels the GPU backend has not written back. Both
             * reads below materialize exactly the `bytes` they read, as a CPU read does:
             * ge_read_span for the span, MEM_R32 for each word. */
            const uint8_t *clut_src = ge_read_span(ge.clut_addr, bytes);
            if (clut_src) {
                memcpy(ge.clutram, clut_src, bytes);
            } else {
                for (uint32_t i = 0; i < bytes; i += 4) {
                    uint32_t w = MEM_R32(ge.clut_addr + i);
                    memcpy(&ge.clutram[i], &w, 4);
                }
            }
            if (s_ge_timing_model) ge_time_clut_load(bytes);
            ge.clut_gen++;
            if (s_cpu_profile) s_cpu_profile_stats.clut_loads++;
            ge_cpu_profile_end(GE_CPU_CLUT_LOAD, profile_started);
            break;
        }
        case GE_CLUTADDR:      ge.clut_addr=(ge.clut_addr&0xFF000000)|(data&0x00FFFFFF); s_ge_clut_addr_new=s_ge_timing_model; break;
        case GE_CLUTADDRUPPER: ge.clut_addr=(ge.clut_addr&0x00FFFFFF)|((data&0xFF0000)<<8); s_ge_clut_addr_new=s_ge_timing_model; break;
        case GE_CLUTFORMAT: ge.clut_fmt=data; break;
    default: return 0;
    }
    return 1;
}

/* Register-write commands: blend modes, clear mode and the block transfer. Returns 0 when `cmd` is not one of them. */
static int ge_cmd_blend_transfer(uint32_t cmd, uint32_t data) {
    switch (cmd) {
        case GE_BLENDMODE:  ge.blend_mode=data; break;
        case GE_BLENDFIXEDA: ge.blend_fixa=data; break;
        case GE_BLENDFIXEDB: ge.blend_fixb=data; break;
        case GE_CLEARMODE:  ge.clear_mode=data; ge.clear=data&1; break;

        /* ---- Block transfer ---- */
        case GE_TRANSFERSRC:    ge.xf_src  = data; break;
        case GE_TRANSFERSRCW:   ge.xf_srcw = data; break;
        case GE_TRANSFERDST:    ge.xf_dst  = data; break;
        case GE_TRANSFERDSTW:   ge.xf_dstw = data; break;
        case GE_TRANSFERSRCPOS: ge.xf_spos = data; break;
        case GE_TRANSFERDSTPOS: ge.xf_dpos = data; break;
        case GE_TRANSFERSIZE:   ge.xf_size = data; break;
        case GE_TRANSFERSTART: {
            if (s_wide_d) s_wide_run.count = 0;
            uint64_t profile_started = ge_cpu_profile_begin();
            ge_block_transfer(data);
            if (s_cpu_profile) s_cpu_profile_stats.block_transfers++;
            ge_cpu_profile_end(GE_CPU_BLOCK_TRANSFER, profile_started);
            break;
        }
    default: return 0;
    }
    return 1;
}

/* Every register-write command of the list; 0 when `cmd` is none of them. */
static int ge_exec_state_cmd(uint32_t cmd, uint32_t data, uint32_t addr) {
    if (ge_cmd_pipeline_state(cmd, data, addr)) return 1;
    if (ge_cmd_matrices_viewport(cmd, data)) return 1;
    if (ge_cmd_lighting(cmd, data)) return 1;
    return ge_cmd_texture(cmd, data) ||
           ge_cmd_blend_transfer(cmd, data);
}

/* One PRIM command. `prim_cmd` is the address of its op word; `prim_index` counts the list's
 * primitives including this one. */
static void ge_cmd_prim(uint32_t op, uint32_t prim_cmd, uint32_t list_addr, int flight_ge_enabled,
                        unsigned long prim_index) {
        uint64_t profile_started = ge_cpu_profile_begin();
            if (sr_ge_texture_sample_hook && ge.tex_enable && !ge.clear && ge.tex_addr)
            sr_ge_texture_sample_hook(ge.tex_addr, ge.tex_bufw, (uint32_t)ge.tex_h,
                                      ge.tex_fmt & 0xFu, ge_fb_addr(),
                                      ge.fbw ? ge.fbw : 512u, ge.fbfmt & 3u);
        if (flight_ge_enabled)
            sr_flight_record(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_DRAW,
                             list_addr, prim_cmd, (op >> 16) & 7u, op & 0xffffu);
        if (s_ge_timing_model) ge_time_prim_begin(op);
        if (s_texcache_on) texcache_prim(ge.tex_enable && !ge.clear);
        draw_prim(op, prim_index, list_addr, prim_cmd);
        ge_time_prim_end();
        if (s_cpu_profile) {
            s_cpu_profile_stats.primitive_commands++;
            s_cpu_profile_stats.primitive_vertices += op & 0xFFFFu;
        }
        ge_cpu_profile_end(GE_CPU_PRIMITIVE, profile_started);

}

/* One BEZIER or SPLINE command. */
static void ge_cmd_patch(uint32_t op, uint32_t cmd) {
        uint64_t profile_started = ge_cpu_profile_begin();
        if (s_primitive_profile) {
            s_cpu_profile_stats.primitive_profile_patch_commands++;
            s_cpu_profile_stats.primitive_profile_patch_control_vertices +=
                (uint64_t)(op & 0xFFu) * (uint64_t)((op >> 8) & 0xFFu);
        }
        if (s_texcache_on) texcache_prim(ge.tex_enable && !ge.clear);
        if (__builtin_expect(s_scene_fn != NULL, 0)) ge_scene_omit(cmd);
        draw_patch(op, cmd == GE_SPLINE);
        ge_time_prim_end();
        if (s_cpu_profile) s_cpu_profile_stats.primitive_commands++;
        ge_cpu_profile_end(GE_CPU_PRIMITIVE, profile_started);

}

/* SR_GESIGNALLOG: report each SIGNAL behavior a bounded number of times while the
 * command-flow implementation is being validated against real game lists. */
static void ge_log_signal_end(uint32_t list_addr, uint32_t addr, uint32_t pending_signal_op,
                              uint32_t data) {
    static unsigned char signal_seen[256];
    unsigned behavior=(pending_signal_op>>16)&0xFFu;
    static int s_gesiglog = -1;
    if (s_gesiglog < 0) s_gesiglog = getenv("SR_GESIGNALLOG") ? 1 : 0;
    if (s_gesiglog && signal_seen[behavior] < 8) {
        signal_seen[behavior]++;
        fprintf(stderr,
                "GE SIGNAL/END: list=0x%08" PRIx32 " pc=0x%08" PRIx32 " behavior=0x%02x token=0x%04" PRIx32 " end=0x%04" PRIx32 "\n",
                list_addr, addr-8u, behavior, pending_signal_op&0xFFFFu, data&0xFFFFu);
    }
}

int ge_take_signal_fault(char *detail, size_t size) {
    if (!s_ge_signal_fault[0]) return 0;
    if (detail && size) snprintf(detail, size, "%s", s_ge_signal_fault);
    s_ge_signal_fault[0] = '\0';
    return 1;
}

unsigned ge_take_signal_dispatches(GeSignalDispatch *out, unsigned max, int *suspended) {
    unsigned n = s_ge_signal_dispatch_count;
    if (n > max) n = max;
    for (unsigned i = 0; i < n; i++) out[i] = s_ge_signal_dispatch[i];
    if (suspended) *suspended = s_ge_signal_suspended;
    s_ge_signal_dispatch_count = 0u;
    s_ge_signal_suspended = 0;
    return n;
}

static int ge_signal_fail(const char *name, uint32_t signal_pc, const char *why) {
    snprintf(s_ge_signal_fault, sizeof(s_ge_signal_fault),
             "GE SIGNAL %s at 0x%08" PRIx32 ": %s", name, signal_pc, why);
    return -1;
}

/* A SIGNAL and its END (`addr` is the word after the END). For JUMP, CALL and RET this
 * sets *next to where the list goes on, saving or restoring the caller, and returns 1.
 * A JUMP or CALL to an address that is not word-aligned or not readable, a CALL with the
 * list's stack full and a RET with it empty return -1 with the fault recorded: the GE
 * driver reports each, and stops the game on an SDK 2.00 or later title, so the list stops
 * at the SIGNAL. PSP-GE-SIGNAL-002: SUSPEND stops after this END,
 * CONTINUE before the next SIGNAL, FINISH or END. PAUSE and SYNC act at the next
 * FINISH's END, even if this run ends at a stall first. */
static int ge_signal_end(uint32_t signal_op, uint32_t end_data, uint32_t addr, uint32_t *next) {
    static const char *const names[] = {"JUMP", "CALL", "RET", "RJUMP", "RCALL", "OJUMP", "OCALL"};
    static const char *const handlers[] = {"HANDLER_SUSPEND", "HANDLER_CONTINUE"};
    const unsigned behavior = (signal_op >> 16) & 0xFFu;
    const uint32_t signal_pc = addr - 8u;
    if (behavior < 0x10u || behavior > 0x16u) {
        if (behavior == 0x03u || behavior == 0x08u) {
            if (g_ge_signal_state.pending)
                return ge_signal_fail("PAUSE/SYNC", signal_pc, "another request before FINISH");
            g_ge_signal_state.pending = signal_op;
            return 0;
        }
        const int handler = behavior == 0x01u || behavior == 0x02u;
        if (handler && g_ge_signal_handler != 0u) {
            if (s_ge_signal_dispatch_count >= GE_SIGNAL_DISPATCH_MAX)   /* never: a full queue stops */
                return ge_signal_fail(handlers[behavior - 1u], signal_pc, "signal dispatch queue full");
            GeSignalDispatch *d = &s_ge_signal_dispatch[s_ge_signal_dispatch_count++];
            d->id = signal_op & 0xFFFFu;
            d->behaviour = behavior;
            d->after_end = addr;
            if (behavior == 0x01u) {
                s_ge_signal_suspended = 1;
                return 2;
            }
            return 0;
        }
        if (handler) {
            static unsigned char reported[3];
            if (!reported[behavior]) {
                reported[behavior] = 1;
                fprintf(stderr, "GE: SIGNAL %s at 0x%08" PRIx32 " with no signal callback runs on "
                        "after its END (PSP-GE-SIGNAL-002) [reported once]\n",
                        handlers[behavior - 1u], signal_pc);
            }
            return 0;
        }
        char other[24];
        snprintf(other, sizeof other, "behaviour 0x%02x", behavior);
        g_ge_signal_state.standing = behavior == 0x00u || behavior == 0x04u;
        return ge_signal_fail(other, signal_pc, g_ge_signal_state.standing ?
                              "list stays busy until reset" : "this SIGNAL behaviour is not modelled");
    }
    const char *name = names[behavior - 0x10u];
    if (behavior == 0x12u) {
        if (s_sig_sp == 0) return ge_signal_fail(name, signal_pc, "stack underflow");
        const GeSignalFrame *f = &s_sig_stack[--s_sig_sp];
        ge.offset = f->offset;
        ge.base = f->base;
        s_ge_command[GE_BASE] = f->base;
        s_sp = f->hw_sp;
        s_hw_floor = f->hw_floor;
        *next = f->pc;
        return 1;
    }
    const uint32_t off = ((signal_op & 0xFFFFu) << 16) | (end_data & 0xFFFFu);
    uint32_t target = off;                                      /* JUMP, CALL */
    if (behavior == 0x13u || behavior == 0x14u) target = signal_pc + off;   /* from the SIGNAL */
    else if (behavior == 0x15u || behavior == 0x16u) target = ge.offset + off;  /* from ORIGIN */
    target &= 0x0FFFFFFFu;
    /* uofw forms RJUMP/RCALL targets from off/4 words, so they can't misalign there; a
     * relative offset that isn't a multiple of 4 is unmeasured on a PSP and fails closed. */
    if ((target & 3u) != 0u || !sr_guest_span_readable_current(target, 4u))
        return ge_signal_fail(name, signal_pc, "address error");
    if (behavior == 0x11u || behavior == 0x14u || behavior == 0x16u) {
        uint32_t limit = g_ge_signal_stack_limit < GE_SIGNAL_STACK_CAPACITY
                             ? g_ge_signal_stack_limit : GE_SIGNAL_STACK_CAPACITY;
        if (s_sig_sp >= limit) return ge_signal_fail(name, signal_pc, "stack overflow");
        GeSignalFrame *f = &s_sig_stack[s_sig_sp++];
        f->pc = addr & 0x0FFFFFFFu;
        f->offset = ge.offset;
        f->base = ge.base;
        f->hw_sp = s_sp;
        f->hw_floor = s_hw_floor;
        s_hw_floor = s_sp;
    }
    *next = target;
    return 1;
}

/* The list's END (no pending SIGNAL): flush the backend, finish the capture and publish the
 * list's signature and primitive count. `prims` is this run's count, which the capture adds
 * as every earlier run of the list added its own; `list_prims` and `sig` cover the whole
 * list, every run since it started. */
static void ge_list_end(uint32_t list_addr, unsigned long sig, unsigned long prims,
                        unsigned long list_prims, int snap, unsigned long start_nz) {
    extern unsigned long g_tex_nonzero;
    s_ge_run_tail_words++;
    if (s_gpu && s_gpu->flush) {
        uint64_t profile_started = ge_cpu_profile_begin();
        s_gpu->flush("listend");
        if (s_cpu_profile) s_cpu_profile_stats.flushes++;
        ge_cpu_profile_end(GE_CPU_FLUSH, profile_started);
    }
    if (ge_capture_active()) s_capture_total_prims += prims;
    if (snap && g_tex_nonzero>start_nz) ge_snapshot("fb_content.ppm");
    g_ge_list_sig=sig; g_ge_prim_count=list_prims;
    if (s_gewatch > 0 && s_ge_frame >= (uint32_t)s_gewatch_after)
        fprintf(stderr, "GELIST f=%" PRIu32 " list=0x%08" PRIx32 " fbp=0x%08" PRIx32 " prims=%lu writes=%lu nonblack=%lu clearpx=%lu\n",
                s_ge_frame, list_addr, ge_fb_addr(), list_prims,
                g_list_writes, g_list_nonblack, g_list_clearpx);
}

/* Start (or extend) the GE capture for the list about to run, and reset the per-list counters. */
static void ge_list_begin(uint32_t list_addr, int resume) {
    ge_capture_configure();
    /* A CPU store to VRAM since begin drops the capture; this list may begin it again. */
    if (ge_capture_active()) (void)ge_capture_drop_after_cpu_vram_store();
    if (!s_capture_done && !ge_capture_active() && s_ge_frame >= s_capture_frame &&
        s_ge_frame <= s_capture_frame_end) {
        int boundary_ok = !s_gpu || !s_gpu->capture_boundary || s_gpu->capture_boundary();
        if (!boundary_ok) {
            fprintf(stderr, "GE_CAPTURE: GPU boundary materialization failed\n");
        } else if (ge_capture_begin(s_capture_path, s_ge_frame, list_addr, &ge, s_zbuf)) {
            s_capture_total_prims = 0;
        }
    }
    /* begin() records list_addr even when this invocation resumes a stalled list.
     * Each later run of the frame is appended here: a fresh list, or one that goes on from
     * where an earlier run stopped. */
    else if (ge_capture_active() &&
             !(resume ? ge_capture_add_resume(list_addr) : ge_capture_add_list(list_addr))) {
        fprintf(stderr, "GE_CAPTURE: could not append list 0x%08" PRIx32 "\n", list_addr);
        ge_capture_abort();
    }
    /* With the run's stall address, and where it stops (ge_run_list), a replay stops this
     * run where it stopped here instead of running on into the words beyond (#3476). */
    if (ge_capture_active()) ge_capture_note_stall(g_ge_stall_addr);
    g_list_writes=0; g_list_nonblack=0; g_list_clearpx=0;
    g_ge_list_through_cmds=0; g_ge_list_transform_cmds=0;
    g_ge_list_through_vertices=0; g_ge_list_transform_vertices=0;
    g_ge_list_through_sprites=0; g_ge_list_transform_sprites=0;
    g_ge_list_commands=0; s_ge_run_clk=0.0; s_ge_run_tail_words=0; s_ge_prim_lead_clk=0.0; ge_time_prim_end();
}

/* The commands ge_set_draw_observer counts as draws: each can write the framebuffer or depth. */
static int ge_draw_observed(uint32_t op, uint32_t cmd_addr, uint32_t list_addr) {
    switch (op >> 24) {
        case GE_PRIM: case GE_BEZIER: case GE_SPLINE: case GE_VAP: case GE_TRANSFERSTART: break;
        default: return 0;
    }
    if (s_draw_observer(s_draw_observer_ctx, s_draw_observer_index, op, cmd_addr, list_addr))
        return 1;
    s_draw_observer_index++;
    return 0;
}

/* The signature and primitive count of the list's earlier runs: a list that stalls or stops
 * early resumes in a later run, and its END publishes the whole list's totals. */
static unsigned long s_list_sig, s_list_prims;

/* A run that ends before the list's END: the capture counts this run's primitives now (the
 * resumed run counts only its own), and the list's totals carry them to its END. */
static void ge_run_close(unsigned long sig, unsigned long prims) {
    if (ge_capture_active()) s_capture_total_prims += prims;
    s_list_sig = sig;
    s_list_prims += prims;
}

/* A fault in the list's own flow (a RET with an empty call stack, a run that cannot
 * stop to resume): the same named stop as a SIGNAL the driver refuses (ge_signal_fail),
 * which hle_ge.c reports through ge_take_signal_fault; the list stays at `pc`. */
static void ge_list_fail(uint32_t list_addr, uint32_t pc, const char *why) {
    snprintf(s_ge_signal_fault, sizeof(s_ge_signal_fault),
             "GE run 0x%08" PRIx32 " at 0x%08" PRIx32 ": %s", list_addr, pc, why);
}

/* Commands one run executes before it stops at a command boundary and resumes, as a
 * preemption does (ge_run_list_until), so a long list runs on to its END instead of stalling
 * where the guest asked for no stall. A run with no stop flag to resume through stops there
 * by name. */
#define GE_RUN_SLICE_COMMANDS (1ul << 20)

/* List words in VRAM (#3288). MEM_R32 of a VRAM word takes the slow load, which prepares the
 * word's own bytes (sr_guest_vram_read_prepare_bytes: pending GPU pixels or a dirty software
 * depth surface under it are materialized first) and then reads them. A title that keeps its
 * display lists in VRAM paid that per command. The run instead checks a window of up to
 * GE_LIST_WINDOW_BYTES from the word once, with the vertex decoder's ge_vram_quiet_bytes:
 * when nothing would be materialized for any byte inside it, each word's load reads the
 * bytes as they are, so the window's host bytes are what MEM_R32 would return.
 *
 * Only a command that draws or moves bytes can make a quiet byte non-quiet or rewrite it
 * from outside guest memory: PRIM, BEZIER, SPLINE and VAP (pixels and depth), BOUNDINGBOX
 * and LOADCLUT (they read, so they materialize), TRANSFERSTART (a copy, on the CPU or the
 * backend). The run drops the window before the next word after each of them; register
 * writes and flow commands keep it, and a word outside [lo, hi) opens a new one. No guest
 * code runs inside a run. A window whose check fails is remembered, so its words take the
 * per-word load with one failed check for the whole span, not one per word. A capture
 * recording reads (ge_vram_view_span refuses), the word at 0x04084000, a swizzled view and a
 * list in RAM keep the per-word load. SR_GE_LIST_WINDOW_DISABLE (nonzero) turns it off.
 *
 * SR_GE_LIST_WINDOW_MUTANT (ge-list-window-mutants only; never in a product build) breaks it:
 * 1 keeps the window across a draw, 2 does not check the window's lower bound, 3 checks only
 * the first word of the span it serves, 4 serves a window without checking it, 5 never opens
 * one (every VRAM word takes its own checked load, as before the window), 6 keeps it across
 * VAP, 7 across BEZIER and SPLINE, 8 across BOUNDINGBOX, 9 across TRANSFERSTART and LOADCLUT,
 * 10 serves the word at hi (one past the window) and 11 checks one word less than it opens. */
#ifndef SR_GE_LIST_WINDOW_MUTANT
#define SR_GE_LIST_WINDOW_MUTANT 0
#endif
enum { GE_LIST_WINDOW_BYTES = 256 };
typedef struct {
    const uint8_t *host;   /* host bytes of [lo, hi); NULL: no window, or [lo, hi) failed */
    uint32_t lo, hi;
} GeListWindow;
static int s_list_window_on = -1;
unsigned long g_ge_list_vram_words, g_ge_list_vram_checks;

#ifndef SR_GE_VRAM_DECODER_CLI
static int ge_list_window_enabled(void) {
    if (s_list_window_on < 0) {
        const char *disable = getenv("SR_GE_LIST_WINDOW_DISABLE");
        s_list_window_on = !(disable && disable[0] && strcmp(disable, "0") != 0);
    }
    return s_list_window_on;
}
#endif

void ge_list_window_reload_env(void) {
    s_list_window_on = -1;
}

static void ge_list_window_drop(GeListWindow *w) {
    w->host = NULL;
    w->lo = w->hi = 0u;
}

/* The word at addr when no open window holds it. */
static uint32_t ge_list_word_open(GeListWindow *w, uint32_t addr) {
#ifndef SR_GE_VRAM_DECODER_CLI
    if (sr_vram_cpu_aperture(addr)) {
        g_ge_list_vram_words++;
        const int failed_here = w->hi > w->lo && addr >= w->lo && addr <= w->hi - 4u;
        if (!failed_here && ge_list_window_enabled() && SR_GE_LIST_WINDOW_MUTANT != 5) {
            uint32_t n = GE_LIST_WINDOW_BYTES;
            const uint32_t room = 0x00200000u - (SR_PHYS(addr) & 0x001FFFFFu);
            if (n > room) n = room;
            if (addr < 0x04084000u && (uint64_t)addr + n > 0x04084000u) n = 0x04084000u - addr;
            n &= ~3u;
            if (n >= 4u && (addr & 3u) == 0u) {
                g_ge_list_vram_checks++;
#if SR_GE_LIST_WINDOW_MUTANT == 3
                const uint8_t *host = ge_vram_quiet_bytes(addr, 4u);
                if (host && !ge_vram_view_span(addr, n)) host = NULL;
#elif SR_GE_LIST_WINDOW_MUTANT == 4
                const uint8_t *host = ge_vram_view_span(addr, n) ? SR_HOST(addr) : NULL;
#elif SR_GE_LIST_WINDOW_MUTANT == 11
                const uint8_t *host = ge_vram_quiet_bytes(addr, n - 4u);
#else
                const uint8_t *host = ge_vram_quiet_bytes(addr, n);
#endif
                w->host = host;
                w->lo = addr;
                w->hi = addr + n;
                if (host) {
                    uint32_t v;
                    memcpy(&v, host, sizeof v);
                    return v;
                }
            }
        }
        g_ge_list_vram_checks++;   /* the per-word load prepares its own bytes */
    }
#else
    (void)w;
#endif
    return MEM_R32(addr);
}

static inline uint32_t ge_list_word(GeListWindow *w, uint32_t addr) {
#if SR_GE_LIST_WINDOW_MUTANT == 2
    if (w->host && addr <= w->hi - 4u && sr_vram_cpu_aperture(addr)) {
        uint32_t v;
        memcpy(&v, addr >= w->lo ? w->host + (addr - w->lo) : SR_HOST(addr), sizeof v);
        g_ge_list_vram_words++;
        return v;
    }
#elif SR_GE_LIST_WINDOW_MUTANT == 10
    if (w->host && addr >= w->lo && addr <= w->hi) {
        uint32_t v;
        memcpy(&v, w->host + (addr - w->lo), sizeof v);
        g_ge_list_vram_words++;
        return v;
    }
#else
    if (w->host && addr >= w->lo && addr <= w->hi - 4u) {
        uint32_t v;
        memcpy(&v, w->host + (addr - w->lo), sizeof v);
        g_ge_list_vram_words++;
        return v;
    }
#endif
    return ge_list_word_open(w, addr);
}

static uint32_t ge_run_list_inner(uint32_t addr, int resume) {
    if (!s_ge_inited) ge_state_init();
    if (!resume) {
        s_sp = 0;
        s_sig_sp = 0;
        s_hw_floor = 0;
        s_stalled_signal = 0;
        g_ge_signal_state = (GeSignalState){0};
        s_ge_signal_fault[0] = '\0';
        s_ge_signal_dispatch_count = 0u;
        s_ge_signal_suspended = 0;
        s_bbox_visible = 1;
        s_list_sig = 0;
        s_list_prims = 0;
    }
    static int snap=-1; if(snap<0) snap=(getenv("SR_FBDUMP")||getenv("SR_GEDUMP"))?1:0;
    uint32_t list_addr=addr;
    const int flight_ge_enabled = sr_flight_class_enabled(SR_FLIGHT_CLASS_GE);
    ge_list_begin(list_addr, resume);
    const char *log = getenv("SR_GELOG");
    const int trace_walk = log && !strcmp(log, "walk");
    extern unsigned long g_tex_nonzero; unsigned long start_nz=g_tex_nonzero;
    unsigned long sig=s_list_sig; unsigned long prims=0;   /* prims: this run's */
    int pending_signal=s_stalled_signal;
    uint32_t pending_signal_op=s_stalled_signal ? s_stalled_signal_op : 0u;
    s_stalled_signal=0;
    GeListWindow lw = { NULL, 0u, 0u };
    for (unsigned long guard=0;; guard++) {
        /* Compare 28-bit addresses. The list pointer and sceGeListUpdateStallAddr value may use
         * the uncached mirror (0x4xxxxxxx), while CALL/JUMP/RET targets are masked to 28 bits,
         * so one guest word can arrive under either spelling. A zero stall address still means
         * no fence. */
        if (g_ge_stall_addr && (addr & 0x0FFFFFFFu) == (g_ge_stall_addr & 0x0FFFFFFFu)) {
            if (log) {
                fprintf(stderr, "GE STALL reached: 0x%08" PRIx32 "\n", addr);
            }
            /* A list streamed through stall updates reaches its END in a later run, which
             * counts only its own primitives: count these toward the capture now. */
            ge_run_close(sig, prims);
            s_stalled_signal = pending_signal;
            s_stalled_signal_op = pending_signal_op;
            return addr;
        }
        /* An early stop is a stall the guest did not ask for, so nothing holds it apart from one:
         * every word before addr has run. The first command always runs, so a stop makes
         * progress and a fresh list has its stack reset; a SIGNAL stays with its END. */
        if (s_ge_run_stop && guard != 0 && !pending_signal &&
            (guard >= GE_RUN_SLICE_COMMANDS ||
             atomic_load_explicit(s_ge_run_stop, memory_order_relaxed))) {
            ge_run_close(sig, prims);
            s_ge_run_stopped = 1;
            return addr;
        }
        if (!s_ge_run_stop && guard >= GE_RUN_SLICE_COMMANDS && !pending_signal) {
            ge_run_close(sig, prims);
            ge_list_fail(list_addr, addr, "the list ran 1048576 commands in one run without "
                         "reaching its END or a stall, and this run cannot stop to resume");
            return addr;
        }
        uint32_t op=ge_list_word(&lw, addr);
        if (s_ge_signal_dispatch_count &&
            ((op >> 24) == GE_SIGNAL || (op >> 24) == GE_FINISH || (op >> 24) == GE_END)) {
            s_ge_signal_suspended = (op >> 24) == GE_SIGNAL ? 1 : GE_SIGNAL_BEFORE_FINISH;
            ge_run_close(sig, prims);
            return addr;
        }
        /* A draw observer may stop the run before a draw command: nothing of it has run. */
        if (s_draw_observer && ge_draw_observed(op, addr, list_addr)) return addr;
        if (trace_walk)
            fprintf(stderr, "GE walk pc=0x%08" PRIx32 " op=0x%08" PRIx32 " depth=%d signal_depth=%" PRIu32 "\n",
                    addr, op, s_sp - s_hw_floor, s_sig_sp);
        addr+=4;
        uint32_t cmd=op>>24, data=op&0xFFFFFF;
        s_ge_state_serial++;   /* any command may change state that light_consts() caches */
        s_ge_command[cmd] = data;
        g_ge_list_commands++;
        if (s_cpu_profile) s_cpu_profile_stats.commands++;
        sig=sig*1000003ul+op;
        switch (cmd) {
            case GE_NOP: case 0xFF: break;   /* 0xFF = GE_CMD_NOP_FF (padding, PPSSPP) */
            /* Long runs of matrix words need only the matrix handler. */
            case 0x2B: ge_bone_data(data); break;
            case GE_WORLDMATRIXDATA: case GE_VIEWMATRIXDATA: case GE_PROJMATRIXDATA:
                if (!ge_cmd_matrices_viewport(cmd, data)) ge_note_unhandled_cmd(cmd, op);
                break;
            /* Immediate-mode vertex registers. Only VAP submits; the other nine
             * commands update the registers consumed by the next VAP. */
            case GE_VSCX: case GE_VSCY: case GE_VSCZ:
            case GE_VTCS: case GE_VTCT: case GE_VTCQ:
            case GE_VCV: case GE_VAP: case GE_VFC: case GE_VSCV:
                if (cmd == GE_VAP) {
                    if (__builtin_expect(s_scene_fn != NULL, 0)) ge_scene_omit(cmd);
                    prims += (unsigned long)ge_imm_vertex(data);
#if SR_GE_LIST_WINDOW_MUTANT != 6
                    ge_list_window_drop(&lw);
#endif
                }
                break;

            case GE_PRIM:
                prims++;
                ge_cmd_prim(op, addr - 4, list_addr, flight_ge_enabled, prims);   /* op word address (addr already advanced) */
#if SR_GE_LIST_WINDOW_MUTANT != 1
                ge_list_window_drop(&lw);
#endif
                break;
            case GE_BEZIER: case GE_SPLINE:
                prims++;
                ge_cmd_patch(op, cmd);
#if SR_GE_LIST_WINDOW_MUTANT != 7
                ge_list_window_drop(&lw);
#endif
                break;
            case GE_JUMP: addr=ge_rel_addr(data&0x00FFFFFCu); break;
            /* Conditional object rendering (sceGuBeginObject/sceGuEndObject): BJUMP branches,
             * addressed like JUMP, when the last BOUNDINGBOX found its box not visible. */
            case GE_BJUMP:
                if (!s_bbox_visible) addr=ge_rel_addr(data&0x00FFFFFCu);
                break;
            case GE_BOUNDINGBOX:
                s_bbox_visible = ge_bounding_box_visible(data & 0xFFFFu);
                ge_advance_vertices(data & 0xFFFFu);
#if SR_GE_LIST_WINDOW_MUTANT != 8
                ge_list_window_drop(&lw);
#endif
                break;
            case GE_CALL:
                if (s_sp - s_hw_floor >= GE_CALL_DEPTH) break;   /* the PSP skips it */
                s_stack_pc[s_sp]=addr; s_stack_offset[s_sp]=ge.offset; s_sp++;
                addr=ge_rel_addr(data&0x00FFFFFCu);
                break;
            /* A RET with nothing to return to (an empty stack, or the floor a SIGNAL CALL set) has
             * no modelled result: the list stops there by name instead of running on into the
             * words after it. */
            case GE_RET:
                if (s_sp<=s_hw_floor) {
                    ge_run_close(sig, prims);
                    ge_list_fail(list_addr, addr - 4u, "RET with an empty call stack");
                    return addr - 4u;
                }
                s_sp--; addr=s_stack_pc[s_sp]&0x0FFFFFFFu; ge.offset=s_stack_offset[s_sp];
                break;
            case GE_SIGNAL:
                /* SIGNAL semantics are selected by bits 16..23 and completed by the following
                 * END word.  Preserve the full word so the paired END can decode the behavior.
                 * SR_GESIGNALLOG reports each behavior a bounded number of times while the
                 * command-flow implementation is being validated against real game lists. */
                pending_signal=1; pending_signal_op=op; break;
            case GE_FINISH:
                s_ge_run_tail_words++;   /* FINISH and the END after it are part of T0 */
                s_ge_finish_id = data & 0xFFFFu;
                g_ge_signal_state.finish_seen = g_ge_signal_state.pending != 0;
                if (flight_ge_enabled)
                    sr_flight_record(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_FINISH_COMMAND,
                                     list_addr, addr - 4u, data, 0u);
                pending_signal=0;
                break;  /* END that follows terminates the list */
            case GE_END:
                if (pending_signal) {
                    ge_log_signal_end(list_addr, addr, pending_signal_op, data);
                    uint32_t signal_next = 0;
                    int flow = ge_signal_end(pending_signal_op, data, addr, &signal_next);
                    pending_signal=0; pending_signal_op=0;
                    if (flow < 0) {                  /* stop at the SIGNAL: a named fault */
                        ge_run_close(sig, prims);
                        return addr - 8u;
                    }
                    if (flow == 2) {                 /* a handler call first: stop after the END */
                        ge_run_close(sig, prims);
                        return addr;
                    }
                    if (flow > 0) addr = signal_next;
                    break;
                }
                if (g_ge_signal_state.pending) {
                    const uint32_t signal = g_ge_signal_state.pending;
                    if (!g_ge_signal_state.finish_seen) {
                        ge_list_fail(list_addr, addr - 4u, "SIGNAL PAUSE/SYNC reached END without FINISH");
                        ge_run_close(sig, prims);
                        return addr - 4u;
                    }
                    g_ge_signal_state.pending = 0;
                    g_ge_signal_state.finish_seen = 0;
                    s_ge_finish_id = 0;
                    s_ge_run_tail_words++;
                    if (((signal >> 16) & 0xffu) == 0x08u) break;
                    /* Even a NULL handler leaves a pause for the queue to honour. */
                    s_ge_signal_dispatch[0] = (GeSignalDispatch){signal & 0xffffu, 0x03u, addr};
                    s_ge_signal_dispatch_count = 1;
                    s_ge_signal_suspended = 1;
                    ge_run_close(sig, prims);
                    return addr;
                }
                g_ge_signal_state.after_end = addr;
                ge_list_end(list_addr, sig, prims, s_list_prims + prims, snap, start_nz);
                s_list_sig = 0;
                s_list_prims = 0;
                return 0;
            default:
                if (!ge_exec_state_cmd(cmd, data, addr)) ge_note_unhandled_cmd(cmd, op);
#if SR_GE_LIST_WINDOW_MUTANT != 9
                if (cmd == GE_TRANSFERSTART || cmd == GE_LOADCLUT) ge_list_window_drop(&lw);
#endif
                break;
        }
    }
}

/* Direct save states (state_direct.h). Between two lists the GE keeps its registers, palette
 * memory and the last immediate-mode vertices; the CALL and SIGNAL stacks and the BOUNDINGBOX
 * verdict start anew with each list, and hle_ge.c refuses a state while a list is in flight. The
 * depth surface is written back to guest VRAM before a state is taken (sr_ge_vram_read_prepare),
 * and its host copy goes with it, so the next depth test reads the same cache. Caches keyed on
 * the state's serial number are the host's: a load moves the serial on. */
int ge_state_quiet(char *why, size_t cap) {
    const char *owner = s_gpu ? "the Vulkan GE renderer owns targets and depth"
                      : s_wide_d ? "widescreen Fill has canvases"
                      : s_twin_mode > 0 ? "the enhanced twin has a picture of its own"
                      : s_motion_tap ? "a motion listener is attached" : NULL;
    if (!owner) return 1;
    snprintf(why, cap, "GE renderer: %s, which has no exporter", owner);
    return 0;
}

/* 1 when every register the walk loaded is one a display list could have left: ge.c indexes its
 * arrays with these and tests only what a command word cannot rule out. */
static int ge_state_in_range(void) {
    const int cursors[] = {ge.world_num, ge.view_num, ge.proj_num, ge.bone_num, ge.tgen_num};
    for (size_t i = 0; i < sizeof cursors / sizeof cursors[0]; i++)
        if (cursors[i] < 0) return 0;
    const int scissor[] = {ge.scis_x1, ge.scis_y1, ge.scis_x2, ge.scis_y2};
    for (size_t i = 0; i < sizeof scissor / sizeof scissor[0]; i++)
        if (scissor[i] < 0 || scissor[i] > 0x3FF) return 0;
    const int right = ge.scis_x2, bottom = ge.scis_y2;
    ge_bound_drawing(s_scissor_end, s_region_end);
    if (ge.scis_x2 != right || ge.scis_y2 != bottom) return 0;
    if (ge.tex_fmt > 0xFu || ge.tex_max_level > 7u) return 0;
    for (size_t i = 0; i < sizeof ge.tex_mip_wlog2; i++)
        if (ge.tex_mip_wlog2[i] > 0xFu || ge.tex_mip_hlog2[i] > 0xFu) return 0;
    if (s_prim_tail.type < -1 || s_prim_tail.type > 6 || s_prim_tail.n < 0 || s_prim_tail.n > 2) return 0;
    if (!s_zbuf_guest_valid) return !s_zbuf_guest_dirty;
    uint32_t first, end;
    return ge_zbuf_layout_valid(s_zbuf_guest_base, s_zbuf_guest_stride, !s_zbuf_guest_16bit, &first, &end) &&
           s_zbuf_guest_rows == ge_zbuf_rows(s_zbuf_guest_base, s_zbuf_guest_stride) &&
           s_zbuf_guest_first == first && s_zbuf_guest_end == end;
}

void ge_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, ge);
    SR_STATE_FIELD(io, s_ge_command);
    SR_STATE_FIELD(io, s_ge_inited);
    SR_STATE_FIELD(io, s_scissor_end);   /* the ends as written; ge has the nearer of the two */
    SR_STATE_FIELD(io, s_region_end);
    SR_STATE_FIELD(io, s_clut_last_bytes);
    SR_STATE_FIELD(io, s_clut_max_bytes);
    SR_STATE_FIELD(io, s_ge_finish_id);
    SR_STATE_FIELD(io, s_ge_frame);
    SR_STATE_FIELD(io, s_imm_prim);
    SR_STATE_FIELD(io, s_imm_flags);
    SR_STATE_FIELD(io, s_imm_n);
    SR_STATE_FIELD(io, s_imm_win);
    SR_STATE_FIELD(io, s_prim_tail);     /* a PRIM of type 7 goes on with them in a later list */
    SR_STATE_FIELD(io, s_ge_tex_time_lines);   /* what SR_GE_TIMING=1 charges for the next texture depends on them */
    SR_STATE_FIELD(io, s_ge_clut_addr_new);    /* and for the next palette */
    SR_STATE_FIELD(io, s_zbuf);
    SR_STATE_FIELD(io, s_zbuf_guest_base);
    SR_STATE_FIELD(io, s_zbuf_guest_stride);
    SR_STATE_FIELD(io, s_zbuf_guest_rows);
    SR_STATE_FIELD(io, s_zbuf_guest_first);
    SR_STATE_FIELD(io, s_zbuf_guest_end);
    SR_STATE_FIELD(io, s_zbuf_guest_valid);
    SR_STATE_FIELD(io, s_zbuf_guest_dirty);
    SR_STATE_FIELD(io, s_zbuf_guest_16bit);
    SR_STATE_FIELD(io, s_ge_proj_readback);
    if (io->loading) {
        if (!io->failed && !ge_state_in_range()) sr_state_fail(io, "a GE register is out of range");
        g_sr_vram_read_pending = s_zbuf_guest_dirty;
        ge_state_note_external_write();
    }
}

uint32_t ge_framebuffer(void) { return ge_fb_addr(); }

static const char *ge_vramdump_format_name(uint32_t format) {
    static const char *const names[] = {
        "5650", "5551", "4444", "8888", "CLUT4", "CLUT8", "CLUT16",
        "CLUT32", "DXT1", "DXT3", "DXT5", "DEPTH16"
    };
    return format < sizeof names / sizeof names[0] ? names[format] : "UNKNOWN";
}

static int ge_vramdump_addr_in_vram(uint32_t address) {
    uint32_t phys = address & 0x1FFFFFFFu;
    return phys >= GE_CAPTURE_VRAM_BASE &&
           phys < GE_CAPTURE_VRAM_BASE + GE_CAPTURE_VRAM_SIZE;
}

static uint64_t ge_vramdump_surface_size(uint32_t width, uint32_t height,
                                         uint32_t stride, uint32_t format) {
    uint64_t row = stride ? stride : width;
    uint64_t rows = height;
    switch (format) {
        case 0: case 1: case 2: case 6: case 11: return row * rows * 2u;
        case 3: case 7: return row * rows * 4u;
        case 4: return ((row + 1u) / 2u) * rows;
        case 5: return row * rows;
        case 8: return ((row + 3u) / 4u) * ((rows + 3u) / 4u) * 8u;
        case 9: case 10: return ((row + 3u) / 4u) * ((rows + 3u) / 4u) * 16u;
        default: return 0;
    }
}

int ge_vram_decode_bound_texture(uint32_t *out, size_t capacity) {
    uint64_t bytes;
    if (!out || ge.tex_w <= 0 || ge.tex_h <= 0 || ge.tex_w > (int)GE_VRAM_VIEW_MAX_WIDTH ||
        ge.tex_h > (int)GE_VRAM_VIEW_MAX_HEIGHT ||
        (size_t)ge.tex_w * (size_t)ge.tex_h > capacity || ge.tex_fmt > 10u)
        return 0;
    /* A running GE capture would record these reads, and its replay mode reads captured
     * memory instead of the guest's: the viewer stays out of both. */
#ifndef SR_GE_VRAM_DECODER_CLI
    if (g_ge_capture_active) return 0;
#endif
    bytes = ge_vramdump_surface_size((uint32_t)ge.tex_w, (uint32_t)ge.tex_h,
                                     ge.tex_bufw ? ge.tex_bufw : (uint32_t)ge.tex_w,
                                     ge.tex_fmt);
    if (!bytes || bytes > 0x00400000u ||
        !sr_guest_span_readable_current(ge.tex_addr, (uint32_t)bytes))
        return 0;
    ge_decode_tex_rgba(out);
    return 1;
}

/* A GE-local offset (below 2 MiB) or any view of VRAM, as its 0x04000000 address: the fold
 * ge_fb_addr() applies to the draw target. Any other address is left as it is. */
static uint32_t ge_vram_view_fold(uint32_t addr) {
    return ge_is_vram_view(addr) ? ge_vram_fold(addr) : addr;
}

void ge_vram_view_sources(uint32_t shown_addr, uint32_t shown_stride, uint32_t shown_fmt,
                          int shown_valid, GeVramSources *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    /* The display is 480 x 272 whatever buffer it scans out. */
    if (shown_valid) {
        GeVramWindow w = { shown_addr, shown_stride, 480u, 272u, shown_fmt & 3u };
        out->window[GE_VRAM_VIEW_DISPLAY] = w;
        out->present[GE_VRAM_VIEW_DISPLAY] = 1;
    }
    if (ge.fbw) {
        GeVramWindow w = { ge_fb_addr(), ge.fbw, 480u, 272u, ge.fbfmt & 3u };
        out->window[GE_VRAM_VIEW_DRAW] = w;
        out->present[GE_VRAM_VIEW_DRAW] = 1;
    }
    if (ge.zbp) {
        GeVramWindow w = { ge_vram_view_fold(ge.zbp), ge.zbw ? ge.zbw : (ge.fbw ? ge.fbw : 512u),
                           480u, 272u, GE_VRAM_VIEW_DEPTH16 };
        out->window[GE_VRAM_VIEW_DEPTH] = w;
        out->present[GE_VRAM_VIEW_DEPTH] = 1;
    }
    if (ge.tex_addr && ge.tex_w > 0 && ge.tex_h > 0) {
        GeVramWindow w = { ge.tex_addr, ge.tex_bufw ? ge.tex_bufw : (uint32_t)ge.tex_w,
                           (uint32_t)ge.tex_w, (uint32_t)ge.tex_h, ge.tex_fmt };
        out->window[GE_VRAM_VIEW_TEXTURE] = w;
        out->present[GE_VRAM_VIEW_TEXTURE] = 1;
        out->texture_swizzled = ge.tex_swizzle != 0;
    }
}

int ge_vram_view_decode(int texture, const GeVramWindow *window, uint32_t *out,
                        size_t capacity, uint32_t *width, uint32_t *height) {
    uint32_t w, h;
    if (width) *width = 0u;
    if (height) *height = 0u;
    if (!out || (!texture && !window)) return GE_VRAM_VIEW_NO_ROOM;
    if (texture) {
        if (!ge_vram_decode_bound_texture(out, capacity)) return GE_VRAM_VIEW_TEXTURE_REFUSED;
        w = (uint32_t)ge.tex_w;
        h = (uint32_t)ge.tex_h;
    } else {
        if ((uint64_t)window->width * window->height > capacity) return GE_VRAM_VIEW_NO_ROOM;
        if (!ge_vram_decode_surface(window->addr, window->width, window->height, window->stride,
                                    window->format, out))
            return GE_VRAM_VIEW_UNREADABLE;
        w = window->width;
        h = window->height;
    }
    for (size_t i = 0; i < (size_t)w * h; i++) out[i] |= 0xFF000000u;
    if (width) *width = w;
    if (height) *height = h;
    return GE_VRAM_VIEW_SHOWN;
}

static void ge_vramdump_surface(FILE *file, int *first, const char *name,
                                const char *kind, uint32_t addr, uint32_t width,
                                uint32_t height, uint32_t stride, uint32_t format,
                                int swizzled, const uint8_t *data, size_t data_size) {
    if (!*first) fputc(',', file);
    *first = 0;
    fprintf(file,
            "{\"name\":\"%s\",\"kind\":\"%s\",\"addr\":\"0x%08" PRIx32 "\","
            "\"width\":%" PRIu32 ",\"height\":%" PRIu32 ",\"stride\":%" PRIu32 ",\"format\":\"%s\","
            "\"format_code\":%" PRIu32 ",\"size_bytes\":%llu,\"swizzled\":%s",
            name, kind, addr, width, height, stride,
            ge_vramdump_format_name(format), format,
            (unsigned long long)ge_vramdump_surface_size(width, height, stride, format),
            swizzled ? "true" : "false");
    if (format == 11u)
        fprintf(file, ",\"address_xor\":\"0x2040\",\"depth_8888\":%s", ge.fbfmt == 3u ? "true" : "false");
    if (data) {
        fputs(",\"data_hex\":\"", file);
        for (size_t i = 0; i < data_size; i++) fprintf(file, "%02x", data[i]);
        fputc('"', file);
    }
    fputc('}', file);
}

/* The SR_VRAMDUMP captures this run wrote, oldest first, for the VRAM viewer's Capture row
 * (#314): each capture's VBLANK, the viewer's sources as the GE state and the display named
 * them at that present, and where its raw image went, with a digest of the bytes written so a
 * file changed or replaced since is refused rather than shown as that capture. */
typedef struct {
    uint32_t vblank;
    uint64_t digest;
    GeVramSources sources;
    int depth_8888;
    char image_path[1024];
} GeVramCaptureRecord;
static GeVramCaptureRecord s_vram_captures[GE_VRAM_CAPTURE_MAX];
static unsigned s_vram_capture_count;

/* FNV-1a, 64-bit: a check that the image read back is the image written, not a secret. */
static uint64_t ge_vram_capture_digest(const uint8_t *bytes, size_t size) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < size; i++) {
        hash ^= bytes[i];
        hash *= 0x00000100000001B3ull;
    }
    return hash;
}

int ge_vramdump_write(const char *directory, uint32_t vblank,
                      uint32_t display_addr, uint32_t display_stride,
                      uint32_t display_format) {
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    char image_name[64], image_path[1024], sidecar_path[1024];
    FILE *image = NULL, *sidecar = NULL;
    uint32_t clut_command, clut_bytes, clut_format, clut_stride;
    uint64_t digest;
    int first_surface = 1, ok = 0;

    if (!directory || !directory[0]) return 0;
    if (s_gpu && s_gpu->capture_boundary && !s_gpu->capture_boundary()) {
        fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (GPU readback boundary unavailable)\n", vblank);
        return 0;
    }
    if (!sr_guest_span_readable_current(GE_CAPTURE_VRAM_BASE, GE_CAPTURE_VRAM_SIZE)) {
        fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (guest VRAM span unavailable)\n", vblank);
        return 0;
    }
    if (snprintf(image_name, sizeof image_name, "vram_%" PRIu32 ".bin", vblank) >= (int)sizeof image_name ||
        snprintf(image_path, sizeof image_path, "%s/%s", directory, image_name) >= (int)sizeof image_path ||
        snprintf(sidecar_path, sizeof sidecar_path, "%s/vram_%" PRIu32 ".json", directory, vblank) >= (int)sizeof sidecar_path) {
        fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (output path too long)\n", vblank);
        return 0;
    }

    image = fopen(image_path, "wb");
    if (!image) {
        fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (cannot open raw image)\n", vblank);
        return 0;
    }
    digest = ge_vram_capture_digest((const uint8_t *)SR_HOST(GE_CAPTURE_VRAM_BASE),
                                    GE_CAPTURE_VRAM_SIZE);
    {
        size_t written = fwrite(SR_HOST(GE_CAPTURE_VRAM_BASE), 1,
                                GE_CAPTURE_VRAM_SIZE, image);
        int close_result = fclose(image);
        image = NULL;
        if (written != GE_CAPTURE_VRAM_SIZE || close_result != 0) {
            remove(image_path);
            fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (raw image write incomplete)\n", vblank);
            return 0;
        }
    }

    clut_command = ge_get_cmd(GE_LOADCLUT);
    clut_bytes = (clut_command & 0x3Fu) * 32u;
    if (clut_bytes > sizeof ge.clutram) clut_bytes = (uint32_t)sizeof ge.clutram;
    clut_format = ge.clut_fmt;
    clut_stride = clut_bytes / ((clut_format & 3u) == 3u ? 4u : 2u);
    sidecar = fopen(sidecar_path, "wb");
    if (!sidecar) {
        remove(image_path);
        fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (cannot open JSON sidecar)\n", vblank);
        return 0;
    }

    fprintf(sidecar,
            "{\"schema\":\"nakagawa-vram-dump-v1\",\"vblank\":%" PRIu32 ","
            "\"vram\":{\"base\":\"0x%08" PRIx32 "\",\"size_bytes\":%" PRIu32 ",\"image_file\":\"%s\"},",
            vblank, (uint32_t)GE_CAPTURE_VRAM_BASE, (uint32_t)GE_CAPTURE_VRAM_SIZE, image_name);
    fprintf(sidecar,
            "\"display_framebuffer\":{\"addr\":\"0x%08" PRIx32 "\",\"width\":480,"
            "\"height\":272,\"stride\":%" PRIu32 ",\"format\":\"%s\",\"format_code\":%" PRIu32 ","
            "\"swizzled\":false},",
            display_addr, display_stride, ge_vramdump_format_name(display_format), display_format);
    fprintf(sidecar,
            "\"draw_framebuffer\":{\"addr\":\"0x%08" PRIx32 "\",\"width\":480,"
            "\"height\":272,\"stride\":%" PRIu32 ",\"format\":\"%s\",\"format_code\":%" PRIu32 ","
            "\"swizzled\":false},",
            ge.fbp, ge.fbw, ge_vramdump_format_name(ge.fbfmt & 3u), (uint32_t)(ge.fbfmt & 3u));
    const uint32_t depth_addr = ge_vram_view_fold(ge.zbp);
    fprintf(sidecar,
            "\"depth_buffer\":{\"addr\":\"0x%08" PRIx32 "\",\"width\":480,"
            "\"height\":272,\"stride\":%" PRIu32 ",\"format\":\"DEPTH16\","
            "\"format_code\":11,\"swizzled\":false,\"address_xor\":\"0x2040\",\"depth_8888\":%s},",
            depth_addr, zbuf_stride(), ge.fbfmt == 3u ? "true" : "false");
    fprintf(sidecar, "\"texture_enabled\":%s,\"texture_levels\":[",
            ge.tex_enable ? "true" : "false");
    {
        int first_level = 1;
        for (uint32_t level = 0; level < 8u; level++) {
            uint32_t address_low = ge_get_cmd(GE_TEXADDR0 + level);
            uint32_t buffer_width = ge_get_cmd(GE_TEXBUFWIDTH0 + level);
            uint32_t size_word = ge_get_cmd(GE_TEXSIZE0 + level);
            uint32_t address = (address_low & 0x00FFFFFFu) |
                               ((buffer_width & 0x00FF0000u) << 8);
            uint32_t width = 1u << (size_word & 0xFu);
            uint32_t height = 1u << ((size_word >> 8) & 0xFu);
            uint32_t stride = buffer_width & 0xFFFFu;
            if (!stride) stride = width;
            if (!address) continue;
            if (!first_level) fputc(',', sidecar);
            first_level = 0;
            fprintf(sidecar,
                    "{\"level\":%" PRIu32 ",\"addr\":\"0x%08" PRIx32 "\",\"width\":%" PRIu32 ","
                    "\"height\":%" PRIu32 ",\"stride\":%" PRIu32 ",\"format\":\"%s\","
                    "\"format_code\":%" PRIu32 ",\"size_bytes\":%llu,\"swizzled\":%s,\"in_vram\":%s}",
                    level, address, width, height, stride,
                    ge_vramdump_format_name(ge.tex_fmt & 0xFu), (uint32_t)(ge.tex_fmt & 0xFu),
                    (unsigned long long)ge_vramdump_surface_size(
                        width, height, stride, ge.tex_fmt & 0xFu),
                    ge.tex_swizzle ? "true" : "false",
                    ge_vramdump_addr_in_vram(address) ? "true" : "false");
        }
    }
    fprintf(sidecar,
            "],\"clut\":{\"addr\":\"0x%08" PRIx32 "\",\"size_bytes\":%" PRIu32 ","
            "\"stride\":%" PRIu32 ",\"format\":\"%s\",\"format_code\":%" PRIu32 ","
            "\"format_word\":\"0x%08" PRIx32 "\",\"swizzled\":false,\"loaded_bytes\":%" PRIu32 ","
            "\"loaded_data_hex\":\"",
            ge.clut_addr, clut_bytes, clut_stride,
            ge_vramdump_format_name(clut_format & 3u), (uint32_t)(clut_format & 3u),
            clut_format, clut_bytes);
    for (size_t i = 0; i < sizeof ge.clutram; i++) fprintf(sidecar, "%02x", ge.clutram[i]);
    fputs("\"},\"surfaces\":[", sidecar);

    ge_vramdump_surface(sidecar, &first_surface, "display_framebuffer", "color",
                        display_addr, 480u, 272u, display_stride, display_format, 0, NULL, 0);
    if (ge_vramdump_addr_in_vram(ge.fbp))
        ge_vramdump_surface(sidecar, &first_surface, "draw_framebuffer", "color",
                            ge.fbp, 480u, 272u, ge.fbw, ge.fbfmt & 3u, 0, NULL, 0);
    if (ge.zbp && ge_vramdump_addr_in_vram(depth_addr))
        ge_vramdump_surface(sidecar, &first_surface, "depth_buffer", "depth",
                            depth_addr, 480u, 272u, zbuf_stride(), 11u, 0, NULL, 0);
    for (uint32_t level = 0; level < 8u; level++) {
        uint32_t address_low = ge_get_cmd(GE_TEXADDR0 + level);
        uint32_t buffer_width = ge_get_cmd(GE_TEXBUFWIDTH0 + level);
        uint32_t size_word = ge_get_cmd(GE_TEXSIZE0 + level);
        uint32_t address = (address_low & 0x00FFFFFFu) |
                           ((buffer_width & 0x00FF0000u) << 8);
        uint32_t width = 1u << (size_word & 0xFu);
        uint32_t height = 1u << ((size_word >> 8) & 0xFu);
        uint32_t stride = buffer_width & 0xFFFFu;
        char name[32];
        if (!stride) stride = width;
        if (!address || !ge_vramdump_addr_in_vram(address)) continue;
        snprintf(name, sizeof name, "texture_level_%" PRIu32, level);
        ge_vramdump_surface(sidecar, &first_surface, name, "texture", address,
                            width, height, stride,
                            ge.tex_fmt & 0xFu, ge.tex_swizzle, NULL, 0);
    }
    if (clut_bytes && (clut_format & 3u) <= 3u) {
        uint32_t palette_bpp = (clut_format & 3u) == 3u ? 4u : 2u;
        uint32_t entries = clut_bytes / palette_bpp;
        ge_vramdump_surface(sidecar, &first_surface, "clut", "palette",
                            ge.clut_addr, entries, 1u, entries, clut_format & 3u,
                            0, ge.clutram, clut_bytes);
    }
    fputs("]}\n", sidecar);
    ok = !ferror(sidecar);
    if (fclose(sidecar) != 0) ok = 0;
    sidecar = NULL;
    if (!ok) {
        remove(sidecar_path);
        remove(image_path);
        fprintf(stderr, "VRAMDUMP vblank=%" PRIu32 " FAIL (JSON sidecar write incomplete)\n", vblank);
        return 0;
    }
    if (s_vram_capture_count < GE_VRAM_CAPTURE_MAX) {
        GeVramCaptureRecord *record = &s_vram_captures[s_vram_capture_count];
        record->vblank = vblank;
        record->digest = digest;
        record->depth_8888 = ge.fbfmt == 3u;
        ge_vram_view_sources(display_addr, display_stride, display_format, 1, &record->sources);
        snprintf(record->image_path, sizeof record->image_path, "%s", image_path);
        s_vram_capture_count++;
    }
    return 1;
}

unsigned ge_vram_capture_count(void) {
    return s_vram_capture_count;
}

int ge_vram_capture_info(unsigned index, uint32_t *vblank, GeVramSources *sources) {
    if (index >= s_vram_capture_count) return 0;
    if (vblank) *vblank = s_vram_captures[index].vblank;
    if (sources) *sources = s_vram_captures[index].sources;
    return 1;
}

/* Reads capture `index`'s raw image back into a new 2 MiB buffer, or NULL when the file is
 * missing, is not exactly GE_CAPTURE_VRAM_SIZE bytes, or no longer holds the bytes written. */
static uint8_t *ge_vram_capture_load(unsigned index) {
    const GeVramCaptureRecord *record = &s_vram_captures[index];
    uint8_t *image = (uint8_t *)malloc(GE_CAPTURE_VRAM_SIZE);
    FILE *file;
    int whole;
    if (!image) return NULL;
    file = fopen(record->image_path, "rb");
    if (!file) {
        free(image);
        return NULL;
    }
    whole = fread(image, 1, GE_CAPTURE_VRAM_SIZE, file) == GE_CAPTURE_VRAM_SIZE &&
            fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!whole || ge_vram_capture_digest(image, GE_CAPTURE_VRAM_SIZE) != record->digest) {
        free(image);
        return NULL;
    }
    return image;
}

int ge_vram_capture_decode(unsigned index, int texture, const GeVramWindow *window,
                           uint32_t *out, size_t capacity, uint32_t *width, uint32_t *height) {
    uint32_t folded, offset, bpp;
    uint64_t end;
    uint8_t *image;
    if (width) *width = 0u;
    if (height) *height = 0u;
    if (!out || !window) return GE_VRAM_VIEW_NO_ROOM;
    if (index >= s_vram_capture_count) return GE_VRAM_VIEW_CAPTURE_LOST;
    /* Only what the image holds as a linear surface: a swizzled, palette or compressed texture
     * needs the capture's CLUT and the texture decoder, which nk_cli vram runs. */
    if (texture && (window->format > 3u || s_vram_captures[index].sources.texture_swizzled))
        return GE_VRAM_VIEW_CAPTURE_TEXTURE;
    if (!window->width || !window->height || window->width > GE_VRAM_VIEW_MAX_WIDTH ||
        window->height > GE_VRAM_VIEW_MAX_HEIGHT || window->stride < window->width ||
        (window->format > 3u && window->format != GE_VRAM_VIEW_DEPTH16))
        return GE_VRAM_VIEW_UNREADABLE;
    if ((uint64_t)window->width * window->height > capacity) return GE_VRAM_VIEW_NO_ROOM;
    /* The whole window inside the captured 2 MiB, or nothing is read. */
    folded = ge_vram_view_fold(window->addr);
    if ((folded & ~0x001FFFFFu) != GE_CAPTURE_VRAM_BASE) return GE_VRAM_VIEW_UNREADABLE;
    offset = folded & 0x001FFFFFu;
    bpp = window->format == 3u ? 4u : 2u;
    end = offset + ((uint64_t)(window->height - 1u) * window->stride + window->width) * bpp;
    if (end > GE_CAPTURE_VRAM_SIZE) return GE_VRAM_VIEW_UNREADABLE;
    image = ge_vram_capture_load(index);
    if (!image) return GE_VRAM_VIEW_CAPTURE_LOST;
    for (uint32_t y = 0; y < window->height; y++) {
        const uint8_t *row = image + offset + (size_t)y * window->stride * bpp;
        uint32_t *dst = out + (size_t)y * window->width;
        for (uint32_t x = 0; x < window->width; x++) {
            if (window->format == GE_VRAM_VIEW_DEPTH16) {
                const uint32_t at = ge_zbuf_guest_address(offset + (y * window->stride + x) * 2u,
                                                          s_vram_captures[index].depth_8888);
                uint16_t z;
                memcpy(&z, image + at, 2u);
                dst[x] = ge_depth16_gray(z);
            } else {
                dst[x] = ge_direct_texel(row, x, window->format) | 0xFF000000u;
            }
        }
    }
    free(image);
    if (width) *width = window->width;
    if (height) *height = window->height;
    return GE_VRAM_VIEW_SHOWN;
}

#ifdef SR_GE_VRAM_DECODER_CLI
/* The one entry the standalone decoder (ge_vram_cli.c) calls: ge.* is private to this file.
 * `clut_ram` is the 2048-byte CLUT file, or NULL to read the CLUT from the VRAM image at
 * `clut_addr` when that is nonzero. Returns 0 when a read fell outside the captured image. */
int ge_vram_cli_decode(uint32_t addr, uint32_t width, uint32_t height, uint32_t stride,
                       uint32_t format, uint32_t swizzled, uint32_t clut_addr,
                       uint32_t clut_format, const uint8_t *clut_ram, const uint8_t *arena,
                       uint32_t *pixels, int depth_8888) {
    g_ge_capture_active = 0;
    ge.tex_addr = addr;
    ge.tex_w = (int)width;
    ge.tex_h = (int)height;
    ge.tex_bufw = stride;
    ge.tex_fmt = format;
    ge.tex_swizzle = (int)swizzled;
    ge.clut_addr = clut_addr;
    ge.clut_fmt = clut_format;
    if (clut_ram) {
        memcpy(ge.clutram, clut_ram, sizeof ge.clutram);
    } else if (clut_addr) {
        /* The CLI checked that clut_addr lies in the image. The bytes the texture can index
         * (clut_index: the masked index ORed with the start, inside CLUT RAM) must lie in it
         * too; a palette that runs past the image's end is a read outside it, not a wrap to
         * the image's start. Bytes past the end that no index reaches stay zero. */
        const uint32_t offset = clut_addr - GE_CAPTURE_VRAM_BASE;
        const uint32_t entry_bytes = (clut_format & 3u) == 3u ? 4u : 2u;
        const uint32_t start_mask = (clut_format & 3u) == 3u ? 0xFFu : 0x1FFu;
        const uint32_t top_index = (((clut_format >> 8) & 0xFFu) |
                                    ((((clut_format >> 16) & 0x1Fu) << 4) & start_mask)) &
                                   start_mask;
        const uint32_t indexed_bytes = (top_index + 1u) * entry_bytes;
        for (uint32_t i = 0; i < sizeof ge.clutram; i++) {
            if (offset < GE_CAPTURE_VRAM_SIZE && i < GE_CAPTURE_VRAM_SIZE - offset) {
                ge.clutram[i] = arena[offset + i];
            } else {
                ge.clutram[i] = 0;
                if (i < indexed_bytes) ge_vram_cli_bad_read = 1;
            }
        }
    }
    if (format == 11u) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                pixels[y * width + x] = ge_depth16_gray(
                    MEM_R16(ge_depth16_pixel_address(addr + (y * stride + x) * 2u, depth_8888)));
            }
        }
    } else {
        ge_decode_tex_rgba(pixels);
    }
    return !ge_vram_cli_bad_read;
}
#endif /* SR_GE_VRAM_DECODER_CLI */
