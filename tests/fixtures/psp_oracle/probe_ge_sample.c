// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// GE cells for the PSP-3000 oracle, one PRX and one launch per case:
//   CASE=ge-sample (PSP-GE-SAMPLE-001): which texel a through-mode (vertex type bit 23)
//     textured triangle pair and a through-mode sprite show at each pixel, under nearest
//     and bilinear filtering, for 1:1, +0.5-texel, 2x magnification, 20->12 horizontal
//     minification and 16-bit vertex cells.
//   CASE=ge-mip (PSP-GE-MIP-001, #1373): the level of detail and mip level the GE samples, in
//     constant, automatic and slope TEXLEVEL modes, over a texture whose every level is one
//     colour. The cell table and list builder are the block shared with
//     tests/native/hle_thread_selftest.c, as for ge-raster.
//   CASE=ge-raster (PSP-GE-RASTER-001, #343): the raster semantics corpus. Each cell is one
//     raw display list over a 16x4 window of generated source and destination patterns:
//     blend factors and equations, alpha, colour, stencil and depth tests, texture
//     functions, texture formats and CLUT modes, wrap and clamp, triangle coverage, 16-bit
//     framebuffer formats, dithering, pixel masks, logic operations, clear mode and fog.
//     The cell table and list builder are the block shared with tests/native/hle_thread_selftest.c,
//     which runs the same cells through the software GE and compares each window's digest.
//   CASE=ge-light (PSP-GE-LIGHT-001, #1732): the 8-bit colour the GE's per-vertex lighting
//     gives for a specular term (light component 1) and a powered-diffuse term (component 2)
//     over ten specular coefficients, one flat-shaded transform-mode quad per pixel, so a
//     host can compare candidate pow implementations with the hardware.
//   CASE=ge-overlap (PSP-GE-OVERLAP-001, #2109): whether a blended primitive reads what an
//     earlier primitive of the same PRIM command wrote. Overlapping translucent sprites and
//     triangle pairs, in one PRIM and (the control) one PRIM each, over a 16x4 window in 8888
//     and in 5650 with and without dithering.
//   CASE=ge-clut-mip (PSP-GE-MIP-002, #2031): what TEXMODE bit 8 (multi-CLUT) does to the
//     CLUT entry each mip level of a T4, T8 or T16 texture reads, with 8888 and 4444 CLUTs,
//     a short CLUT load over a full one, and the CLUT start offset and index mask.
//   CASE=ge-raster-bounds (PSP-GE-RASTER-002, #2193): whether colour writes past the frame-buffer
//     stride and depth writes past zbw stay in their row or run on linearly into the next, and
//     whether a depth-only clear honours the scissor. Its own section; see there.
//   CASE=ge-depth-round (PSP-GE-RASTER-003, #343): whether the GE truncates or rounds a
//     fractional window depth, read as colour through depth tests in the ge-raster window and
//     list shape. Its own section; see there.
//   CASE=ge-tex-cache (PSP-GE-TEXCACHE-001, #5676, #3311): when a texture that was rewritten shows:
//     in main memory and VRAM, in the same list and the next, with and without a TEXFLUSH.
//   CASE=ge-tex-cache-2 (PSP-GE-TEXCACHE-002): the cache's size, its lines in each format, other reads
//     of the same bytes, GE contexts, and a TEXFLUSH behind a block transfer.
//   CASE=ge-transfer-mirror (PSP-GE-XFER-MIRROR-001, #3578): where the GE's block transfers write
//     and read when a rectangle runs through the 0x04200000 or 0x04600000 VRAM view or crosses
//     0x04200000 or 0x04400000. Game context only; each cell writes only the VRAM it measures
//     and puts it back. Its own section; see there.
//   CASE=ge-depth-bounds (PSP-GE-RASTER-004, #2193): ge-raster-bounds' depth questions again,
//     read as colour through depth tests at columns inside the depth buffer: where a depth write
//     at a column at or past zbw lands, what the depth test reads there, and whether a
//     depth-only clear honours the scissor. Its own section; see there.
//   CASE=ge-family (PSP-GE-FAMILY-001, #2808): the families ge-raster has no cell for: culling,
//     scissor and region rectangles inside the surface, index buffers, vertex formats, swizzled,
//     16-bit and 32-bit index and DXT textures, the drawing area's edge and the near and far
//     planes. Its own section; see there.
//   CASE=ge-exact-blend, ge-exact-texfunc, ge-exact-filter, ge-exact-target and ge-exact-raster
//     (PSP-GE-EXACT-001 to -005, #2808): the rounding of blending, texture functions, bilinear
//     filtering, 16-bit targets with dithering, and fog and interpolation, every pair of 8-bit inputs of
//     a rule in one 256x256 cell. Game context only. Their own section; see there.
//   CASE=ge-time-vertex, ge-time-through, ge-time-texture, ge-time-fill and ge-time-misc
//     (PSP-GE-TIME-001 to -005, #6092): the GE time of the classes src/rt/ge.c's time model marks
//     UNMEASURED_NEAREST. Game context only. Their own section; see there.
//
// ge-sample: each draw is one raw display list (no libpspgu) into a 64x32 8888 framebuffer
// at VRAM offset 0x100000, cleared by the CPU through the uncached VRAM mirror before the list is
// queued. The texture is a 32x32 8888 image in main RAM whose texel (u, v) is
// R = 8u, G = 8v, A = 0xff and, in texture "u", B = 0xff on odd columns (0 on even); in
// texture "v", B = 0xff on odd rows. R and G name the texel; B gives the blend weight of
// the odd column (or row) to 1/255. No blending, alpha test, depth test, fog, dither or
// colour test; texture function REPLACE with RGBA; clamp in u and v. After the GE is idle
// the 16x16 pixel window x 3..18, y 3..18 is read back through the uncached mirror and
// recorded raw, one record per row (out0 = x 3 ... out15 = x 18).
//
// ge-raster: each cell clears the same 8 KiB block, writes its destination pattern into the
// 16x4 window x 16..31, y 8..11 and queues its list; the depth cells also use a 4 KiB depth
// block at VRAM offset 0x110000, written only by the GE. The window is read back raw (16-bit
// formats zero-extended), one record per row (out0 = x 16 ... out15 = x 31).
//
// ge-light: per coefficient k, the 272 normals' z and y bits (seventeen `<k>-zN` and `<k>-yN`
// records), then for family s (specular) and family d (powered diffuse) one draw into the
// same 8 KiB block: a `<f>-<k>-draw` record and the 16x17 window x 16..31, y 8..24 read back
// raw, one `<f>-<k>-rN` record per row. Sample i is the pixel (16 + i % 16, 8 + i / 16).
//
// ge-overlap: per shape and framebuffer format (`<shape>-<format>`), the ge-raster window and
// record shape: a `-draw` record with the GE wait outcome and the window digest, then the
// window x 16..31, y 8..11 read back raw, one `-rN` record per row.
//
// Record stream and log: the same writer, round trip and module lifecycle as
// probe_hle_issues.c (both include probe_hle_harness.h): NAKAGAWA_PSP_META, a NAKAGAWA_PSP_STEP
// before each draw, a `<draw>-draw` record with the GE wait outcome (ge-raster adds the
// window digest), the row records (sixteen `<draw>-rNN` for ge-sample, four `<cell>-rN` for
// ge-raster), a `<case>-done` terminal record whose out0 counts the records, the host0
// round trip and a final NAKAGAWA_PSP_COMPLETE line. Every GE wait is bounded
// (sceGeDrawSync(1) peeks against a deadline); a list that does not finish is a TIMEOUT
// record and every queue is reset (sceGeBreak(1)) before the next draw. The probe writes
// only its own RAM, the 8 KiB framebuffer block at VRAM 0x100000, the depth buffer at
// 0x110000 (ge-raster; under PSP-VRAM-MIRROR-001's 0x2040 XOR its depth words land at 0x112000
// and above, within 0x110000..0x113fff) and host0 logs. ge-raster-bounds and ge-depth-round
// decide a draw's end from their own list's state instead (see their sections), and
// ge-raster-bounds and ge-depth-bounds use the larger VRAM block their sections name, save it
// first and restore it at the end.
//
// XMB context (#3343): the XMB keeps live data in VRAM 0x110000..0x13ffff, so every case that
// writes there (ge-raster, ge-through-z, ge-rtt, ge-raster-bounds, ge-depth-round and
// ge-depth-bounds) draws only when sceDisplayGetFrameBuf reports no framebuffer scanned out,
// this project's game context, and otherwise records every cell SKIP without touching VRAM or
// the GE. The other cases write VRAM only at 0x100000..0x101fff (their depth pointer at 0x110000
// is set with the depth test and depth writes off, so the GE neither reads nor writes there).

#include <pspkernel.h>
#include <pspthreadman.h>
#include <pspiofilemgr.h>
#include <pspiofilemgr_fcntl.h>
#include <pspge.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

PSP_MODULE_INFO("PSP_HLE_MEASURE", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
PSP_HEAP_SIZE_KB(64);

#ifndef PROBE_BUILD_COMMIT
#error PROBE_BUILD_COMMIT is required
#endif

#define GE_CASE_SAMPLE 109
#define GE_CASE_RASTER 123
#define GE_CASE_THROUGH_Z 185
#define GE_CASE_MIP 126
#define GE_CASE_LIGHT 139
#define GE_CASE_OVERLAP 153
#define GE_CASE_CLUT_MIP 154
#define GE_CASE_WEIGHT 157
#define GE_CASE_RTT 158
#define GE_CASE_RASTER_BOUNDS 187
#define GE_CASE_DEPTH_ROUND 188
#define GE_CASE_DEPTH_BOUNDS 192
#define GE_CASE_SOLID_TRIANGLE 193
#define GE_CASE_TRANSFER_MIRROR 201
#define GE_CASE_FAMILY 210
#define GE_CASE_FAMILY_EDGES 215
#define GE_CASE_CORNER_GRID 217
#define GE_CASE_TEX_CACHE 280
#define GE_CASE_EXACT_BLEND 270
#define GE_CASE_EXACT_TEXFUNC 271
#define GE_CASE_EXACT_FILTER 272
#define GE_CASE_EXACT_TARGET 273
#define GE_CASE_EXACT_RASTER 274
#define GE_CASE_EXACT_REST 1272
#define GE_CASE_EXACT_STEPS 289
#define GE_CASE_EXACT_PRIMS 290
#define GE_CASE_DEPTH_VIEWS 294
#define GE_CASE_REGION 304
#define GE_CASE_TALL 311
#define GE_CASE_TEXEL_EDGES 312
#define GE_CASE_MIP_CHAINS 342
#define GE_CASE_RAM_TARGET 343
#define GE_CASE_LINE_TEXELS 344
#define GE_CASE_WIDE 345
#define GE_CASE_SPRITE_TEXELS 346
#define GE_CASE_SPRITE_SIZES 361
#define GE_CASE_SPRITE_SIZES_TWO 362
#define GE_SPRITE_SIZES (PSP_ORACLE_CASE == GE_CASE_SPRITE_SIZES || PSP_ORACLE_CASE == GE_CASE_SPRITE_SIZES_TWO)
#define GE_CASE_TIME_VERTEX 275
#define GE_CASE_TIME_THROUGH 276
#define GE_CASE_TIME_TEXTURE 277
#define GE_CASE_TIME_FILL 278
#define GE_CASE_TIME_MISC 279
#define GE_CASE_TIME_ALL 1275
#define GE_CASE_TEX_CACHE_2 281
/* The two cases that run in the menu too: rows of the menu's second frame buffer, drawn until two draws agree. */
#define GQ_MENU (PSP_ORACLE_CASE == GE_CASE_EXACT_PRIMS || PSP_ORACLE_CASE == GE_CASE_DEPTH_VIEWS)
/* The cases that share the exact cases' lists and draw pictures of their own. */
#define GQ_OWN (GQ_MENU || PSP_ORACLE_CASE == GE_CASE_REGION || PSP_ORACLE_CASE == GE_CASE_TALL || \
                PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS || PSP_ORACLE_CASE == GE_CASE_MIP_CHAINS || \
                PSP_ORACLE_CASE == GE_CASE_RAM_TARGET || PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS || \
                PSP_ORACLE_CASE == GE_CASE_WIDE || PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS || \
                GE_SPRITE_SIZES)
/* All of them: the exact cases and these. */
#define GQ_CASE ((PSP_ORACLE_CASE >= GE_CASE_EXACT_BLEND && PSP_ORACLE_CASE <= GE_CASE_EXACT_RASTER) || \
                 PSP_ORACLE_CASE == GE_CASE_EXACT_REST || GQ_OWN)

#if PSP_ORACLE_CASE == GE_CASE_SAMPLE
#define HLE_CAMPAIGN_ID "ge-sample"
#define HLE_TEST_ID "PSP-GE-SAMPLE-001"
#define HLE_LOG "host0:/ge_sample_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_RASTER
#define HLE_CAMPAIGN_ID "ge-raster"
#define HLE_TEST_ID "PSP-GE-RASTER-001"
#define HLE_LOG "host0:/ge_raster_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_THROUGH_Z
#define HLE_CAMPAIGN_ID "ge-through-z"
#define HLE_TEST_ID "PSP-GE-THROUGHZ-001"
#define HLE_LOG "host0:/ge_through_z_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_MIP
#define HLE_CAMPAIGN_ID "ge-mip"
#define HLE_TEST_ID "PSP-GE-MIP-001"
#define HLE_LOG "host0:/ge_mip_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_LIGHT
#define HLE_CAMPAIGN_ID "ge-light"
#define HLE_TEST_ID "PSP-GE-LIGHT-001"
#define HLE_LOG "host0:/ge_light_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_OVERLAP
#define HLE_CAMPAIGN_ID "ge-overlap"
#define HLE_TEST_ID "PSP-GE-OVERLAP-001"
#define HLE_LOG "host0:/ge_overlap_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_CLUT_MIP
#define HLE_CAMPAIGN_ID "ge-clut-mip"
#define HLE_TEST_ID "PSP-GE-MIP-002"
#define HLE_LOG "host0:/ge_clut_mip_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_WEIGHT
#define HLE_CAMPAIGN_ID "ge-weight"
#define HLE_TEST_ID "PSP-GE-WEIGHT-001"
#define HLE_LOG "host0:/ge_weight_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_RTT
#define HLE_CAMPAIGN_ID "ge-rtt"
#define HLE_TEST_ID "PSP-GE-RTT-001"
#define HLE_LOG "host0:/ge_rtt_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_RASTER_BOUNDS
#define HLE_CAMPAIGN_ID "ge-raster-bounds"
#define HLE_TEST_ID "PSP-GE-RASTER-002"
#define HLE_LOG "host0:/ge_raster_bounds_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_DEPTH_ROUND
#define HLE_CAMPAIGN_ID "ge-depth-round"
#define HLE_TEST_ID "PSP-GE-RASTER-003"
#define HLE_LOG "host0:/ge_depth_round_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_DEPTH_BOUNDS
#define HLE_CAMPAIGN_ID "ge-depth-bounds"
#define HLE_TEST_ID "PSP-GE-RASTER-004"
#define HLE_LOG "host0:/ge_depth_bounds_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_SOLID_TRIANGLE
#define HLE_CAMPAIGN_ID "solid-triangle-8888-v1"
#define HLE_TEST_ID "PSP-GE-PIXEL-001"
#define HLE_LOG "host0:/solid_triangle_8888_v1_log.txt"
static volatile int s_solid_restore_pending;
#elif PSP_ORACLE_CASE == GE_CASE_TRANSFER_MIRROR
#define HLE_CAMPAIGN_ID "ge-transfer-mirror"
#define HLE_TEST_ID "PSP-GE-XFER-MIRROR-001"
#define HLE_LOG "host0:/ge_transfer_mirror_log.txt"
static volatile int s_gx_pending;
#elif PSP_ORACLE_CASE == GE_CASE_CORNER_GRID
#define HLE_CAMPAIGN_ID "ge-corner-grid"
#define HLE_TEST_ID "PSP-GE-FAMILY-003"
#define HLE_LOG "host0:/ge_corner_grid_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_FAMILY_EDGES
#define HLE_CAMPAIGN_ID "ge-family-edges"
#define HLE_TEST_ID "PSP-GE-FAMILY-002"
#define HLE_LOG "host0:/ge_family_edges_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_FAMILY
#define HLE_CAMPAIGN_ID "ge-family"
#define HLE_TEST_ID "PSP-GE-FAMILY-001"
#define HLE_LOG "host0:/ge_family_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
#define HLE_CAMPAIGN_ID "ge-tex-cache"
#define HLE_TEST_ID "PSP-GE-TEXCACHE-001"
#define HLE_LOG "host0:/ge_tex_cache_log.txt"
static volatile int s_tc_pending;
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_REST
#define HLE_CAMPAIGN_ID "ge-exact-rest"
#define HLE_TEST_ID "PSP-GE-EXACT-006"
#define HLE_LOG "host0:/ge_exact_rest_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS
#define HLE_CAMPAIGN_ID "ge-exact-steps"
#define HLE_TEST_ID "PSP-GE-EXACT-007"
#define HLE_LOG "host0:/ge_exact_steps_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_PRIMS
#define HLE_CAMPAIGN_ID "ge-exact-prims"
#define HLE_TEST_ID "PSP-GE-EXACT-008"
#define HLE_LOG "host0:/ge_exact_prims_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_DEPTH_VIEWS
#define HLE_CAMPAIGN_ID "ge-depth-views"
#define HLE_TEST_ID "PSP-GE-DEPTHMAP-001"
#define HLE_LOG "host0:/ge_depth_views_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_REGION
#define HLE_CAMPAIGN_ID "ge-region"
#define HLE_TEST_ID "PSP-GE-REGION-001"
#define HLE_LOG "host0:/ge_region_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_MIP_CHAINS
#define HLE_CAMPAIGN_ID "ge-mip-chains"
#define HLE_TEST_ID "PSP-GE-MIP-003"
#define HLE_LOG "host0:/ge_mip_chains_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_RAM_TARGET
#define HLE_CAMPAIGN_ID "ge-ram-target"
#define HLE_TEST_ID "PSP-GE-RAMTARGET-001"
#define HLE_LOG "host0:/ge_ram_target_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS
#define HLE_CAMPAIGN_ID "ge-line-texels"
#define HLE_TEST_ID "PSP-GE-LINE-001"
#define HLE_LOG "host0:/ge_line_texels_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_WIDE
#define HLE_CAMPAIGN_ID "ge-wide-target"
#define HLE_TEST_ID "PSP-GE-WIDE-001"
#define HLE_LOG "host0:/ge_wide_target_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
#define HLE_CAMPAIGN_ID "ge-sprite-texels"
#define HLE_TEST_ID "PSP-GE-SPRITE-001"
#define HLE_LOG "host0:/ge_sprite_texels_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_SPRITE_SIZES
#define HLE_CAMPAIGN_ID "ge-sprite-sizes"
#define HLE_TEST_ID "PSP-GE-SPRITE-002"
#define HLE_LOG "host0:/ge_sprite_sizes_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_SPRITE_SIZES_TWO
#define HLE_CAMPAIGN_ID "ge-sprite-sizes-two"
#define HLE_TEST_ID "PSP-GE-SPRITE-003"
#define HLE_LOG "host0:/ge_sprite_sizes_two_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TALL
#define HLE_CAMPAIGN_ID "ge-tall"
#define HLE_TEST_ID "PSP-GE-TALL-001"
#define HLE_LOG "host0:/ge_tall_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_BLEND
#define HLE_CAMPAIGN_ID "ge-exact-blend"
#define HLE_TEST_ID "PSP-GE-EXACT-001"
#define HLE_LOG "host0:/ge_exact_blend_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_TEXFUNC
#define HLE_CAMPAIGN_ID "ge-exact-texfunc"
#define HLE_TEST_ID "PSP-GE-EXACT-002"
#define HLE_LOG "host0:/ge_exact_texfunc_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_FILTER
#define HLE_CAMPAIGN_ID "ge-exact-filter"
#define HLE_TEST_ID "PSP-GE-EXACT-003"
#define HLE_LOG "host0:/ge_exact_filter_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_TARGET
#define HLE_CAMPAIGN_ID "ge-exact-target"
#define HLE_TEST_ID "PSP-GE-EXACT-004"
#define HLE_LOG "host0:/ge_exact_target_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_RASTER
#define HLE_CAMPAIGN_ID "ge-exact-raster"
#define HLE_TEST_ID "PSP-GE-EXACT-005"
#define HLE_LOG "host0:/ge_exact_raster_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TIME_ALL
#define HLE_CAMPAIGN_ID "ge-time-all"
#define HLE_TEST_ID "PSP-GE-TIME-006"
#define HLE_LOG "host0:/ge_time_all_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TIME_VERTEX
#define HLE_CAMPAIGN_ID "ge-time-vertex"
#define HLE_TEST_ID "PSP-GE-TIME-001"
#define HLE_LOG "host0:/ge_time_vertex_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TIME_THROUGH
#define HLE_CAMPAIGN_ID "ge-time-through"
#define HLE_TEST_ID "PSP-GE-TIME-002"
#define HLE_LOG "host0:/ge_time_through_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TIME_TEXTURE
#define HLE_CAMPAIGN_ID "ge-time-texture"
#define HLE_TEST_ID "PSP-GE-TIME-003"
#define HLE_LOG "host0:/ge_time_texture_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TIME_FILL
#define HLE_CAMPAIGN_ID "ge-time-fill"
#define HLE_TEST_ID "PSP-GE-TIME-004"
#define HLE_LOG "host0:/ge_time_fill_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TIME_MISC
#define HLE_CAMPAIGN_ID "ge-time-misc"
#define HLE_TEST_ID "PSP-GE-TIME-005"
#define HLE_LOG "host0:/ge_time_misc_log.txt"
#elif PSP_ORACLE_CASE == GE_CASE_TEX_CACHE_2
#define HLE_CAMPAIGN_ID "ge-tex-cache-2"
#define HLE_TEST_ID "PSP-GE-TEXCACHE-002"
#define HLE_LOG "host0:/ge_tex_cache_2_log.txt"
static volatile int s_tc_pending;
#else
#error probe_ge_sample.c has no case for this PSP_ORACLE_CASE
#endif
#if GQ_CASE
static volatile int s_gq_pending;
#endif
#define HLE_DONE_ID HLE_CAMPAIGN_ID "-done"

#include "probe_hle_harness.h"   /* writer, round trip and module lifecycle */

int module_stop(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
#if PSP_ORACLE_CASE == GE_CASE_SOLID_TRIANGLE
    /* A wedged GE may still reference this PRX's list and vertices. */
    if (s_solid_restore_pending) return 1;
#endif
#if PSP_ORACLE_CASE == GE_CASE_TRANSFER_MIRROR
    /* A list of this PRX may still be queued: the GE would read freed memory. */
    if (s_gx_pending) return 1;
#endif
#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE || PSP_ORACLE_CASE == GE_CASE_TEX_CACHE_2
    if (s_tc_pending) return 1;   /* the same for its lists */
#endif
#if GQ_CASE
    if (s_gq_pending) return 1;   /* and for the lists of the exact cases */
#endif
    const SceUID main_thread = s_hle_main_thread;
    if (main_thread < 0) {
        return 1;
    }
    s_hle_stop_requested = 1;
    (void)sceKernelWakeupThread(main_thread);
    SceUInt timeout = HLE_MAIN_STOP_TIMEOUT_US;
    if (sceKernelWaitThreadEnd(main_thread, &timeout) < 0) {
        return 1;
    }
#if PSP_ORACLE_CASE == GE_CASE_SOLID_TRIANGLE
    /* The worker could enter the draw before it observed the stop request.
       Its exit does not release the GE's references to the PRX. */
    if (s_solid_restore_pending) return 1;
#endif
#if PSP_ORACLE_CASE == GE_CASE_TRANSFER_MIRROR
    if (s_gx_pending) return 1;
#endif
#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE || PSP_ORACLE_CASE == GE_CASE_TEX_CACHE_2
    if (s_tc_pending) return 1;
#endif
#if GQ_CASE
    if (s_gq_pending) return 1;
#endif
    if (sceKernelDeleteThread(main_thread) < 0) {
        return 1;
    }
    s_hle_main_thread = -1;
    return 0;
}

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_RASTER || PSP_ORACLE_CASE == GE_CASE_THROUGH_Z || \
    PSP_ORACLE_CASE == GE_CASE_RTT || PSP_ORACLE_CASE == GE_CASE_DEPTH_ROUND || \
    (PSP_ORACLE_CASE >= GE_CASE_EXACT_BLEND && PSP_ORACLE_CASE <= GE_CASE_EXACT_RASTER) || \
    PSP_ORACLE_CASE == GE_CASE_EXACT_REST || PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS || \
    PSP_ORACLE_CASE == GE_CASE_REGION || PSP_ORACLE_CASE == GE_CASE_TALL || PSP_ORACLE_CASE == GE_CASE_MIP_CHAINS || \
    PSP_ORACLE_CASE == GE_CASE_RAM_TARGET || PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS || PSP_ORACLE_CASE == GE_CASE_WIDE || \
    PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS || GE_SPRITE_SIZES || \
    (PSP_ORACLE_CASE >= GE_CASE_TIME_VERTEX && PSP_ORACLE_CASE <= GE_CASE_TIME_MISC) || \
    PSP_ORACLE_CASE == GE_CASE_TIME_ALL

#include <pspdisplay.h>

/* #3343: the XMB keeps live data in VRAM 0x110000..0x13ffff (a 2026-11-30 launch in the XMB
 * context faulted the XMB's graphics thread on a probe's fill there, and the console froze
 * later), and these cases write into that block: ge-raster's and ge-depth-round's depth words
 * (0x112000..0x113fff), ge-through-z's depth and colour blocks (0x110000..0x120fff) and
 * ge-rtt's render target (0x120000..0x120fff). Each therefore draws only when
 * sceDisplayGetFrameBuf reports no framebuffer scanned out (result >= 0 and a null address:
 * standalone PSPLink after a soft reset, this project's game context, as PSP-CPU-TIMING-001
 * recorded). Any scanout, the XMB's included, or an unreadable display refuses the launch
 * before it touches VRAM or the GE: every record is then SKIP with its usual word count (all
 * 0) and the refusal value as its result. No record is added, so a launch that draws writes
 * the stream it always wrote. The refusal value is the scanned-out address, or the call's
 * result when it failed; 0 means draw. */
static uint32_t gs_scanout_refusal(void)
{
    hle_step("display-check");
    void *top = NULL;
    int width = 0;
    int format = -1;
    const int fb_rc = sceDisplayGetFrameBuf(&top, &width, &format, PSP_DISPLAY_SETBUF_IMMEDIATE);
    if (fb_rc < 0) {
        return (uint32_t)fb_rc;
    }
    return (uint32_t)(uintptr_t)top;
}

#endif /* the cases that refuse a scanout before writing VRAM 0x110000..0x13ffff */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_SAMPLE

#define GS_FB_OFFSET 0x00100000u    /* VRAM-relative framebuffer (stride 64, 32 rows) */
#define GS_ZB_OFFSET 0x00110000u    /* depth buffer pointer; depth test and write are off */
#define GS_FB_STRIDE 64u
#define GS_FB_ROWS 32u
#define GS_BG 0x00000000u
#define GS_TEX_LOG2 5u              /* 32x32 texels */
#define GS_TEX_SIDE 32u
#define GS_WIN_X0 3u                /* read-back window x 3..18, y 3..18 */
#define GS_WIN_Y0 3u
#define GS_WIN_SIDE 16u
#define GS_WAIT_POLLS 5000u         /* 5000 x 100 us: a half-second bound per draw */
#define GS_WAIT_POLL_US 100u
#define GS_VTYPE_FLOAT 0x00800183u  /* through | position float | texture float */
#define GS_VTYPE_S16 0x00800102u    /* through | position s16 | texture s16 */

/* One texture mapping. Positions and texel coordinates are the vertex values as given
   (through mode: pixels and texels). */
struct gs_map {
    const char *name;
    uint32_t s16;
    float x0, y0, x1, y1, u0, v0, u1, v1;
};

static const struct gs_map s_gs_maps[6] = {
    {"1to1", 0u, 4.0f, 4.0f, 12.0f, 12.0f, 8.0f, 8.0f, 16.0f, 16.0f},
    {"half", 0u, 4.0f, 4.0f, 12.0f, 12.0f, 8.5f, 8.5f, 16.5f, 16.5f},
    {"mag2", 0u, 4.0f, 4.0f, 12.0f, 12.0f, 8.0f, 8.0f, 12.0f, 12.0f},
    {"min20", 0u, 4.0f, 4.0f, 16.0f, 18.0f, 6.0f, 8.0f, 26.0f, 22.0f},
    {"s16", 1u, 4.0f, 4.0f, 12.0f, 12.0f, 8.0f, 8.0f, 16.0f, 16.0f},
    {"s16min", 1u, 4.0f, 4.0f, 16.0f, 18.0f, 6.0f, 8.0f, 26.0f, 22.0f},
};
static const char *const s_gs_prims[2] = {"tri", "spr"};
static const char *const s_gs_filters[2] = {"near", "lin"};
static const uint32_t s_gs_filter_words[2] = {0x000u, 0x101u};
static const char *const s_gs_texs[2] = {"u", "v"};

static uint32_t s_gs_tex[2][GS_TEX_SIDE * GS_TEX_SIDE] __attribute__((aligned(64)));
static uint32_t s_gs_list[64] __attribute__((aligned(64)));
static float s_gs_vf[6 * 5] __attribute__((aligned(64)));
static int16_t s_gs_vs[6 * 5] __attribute__((aligned(64)));
static uint32_t s_gs_win[GS_WIN_SIDE * GS_WIN_SIDE];

static uint32_t gs_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

static volatile uint32_t *gs_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GS_FB_OFFSET);
}

static void gs_textures(void)
{
    for (unsigned v = 0; v < GS_TEX_SIDE; v++) {
        for (unsigned u = 0; u < GS_TEX_SIDE; u++) {
            const uint32_t base = 0xff000000u | ((v * 8u) << 8) | (u * 8u);
            s_gs_tex[0][v * GS_TEX_SIDE + u] = base | ((u & 1u) ? 0x00ff0000u : 0u);
            s_gs_tex[1][v * GS_TEX_SIDE + u] = base | ((v & 1u) ? 0x00ff0000u : 0u);
        }
    }
}

/* Vertex k of the draw: triangles TL TR BL, BL TR BR; a sprite TL BR. */
static void gs_vertices(const struct gs_map *m, unsigned prim)
{
    static const uint8_t tri[6] = {0u, 1u, 2u, 2u, 1u, 3u};
    static const uint8_t spr[2] = {0u, 3u};
    const unsigned count = prim ? 2u : 6u;
    for (unsigned k = 0; k < count; k++) {
        const unsigned corner = prim ? spr[k] : tri[k];
        const int right = (corner & 1u) != 0;
        const int bottom = (corner & 2u) != 0;
        const float u = right ? m->u1 : m->u0;
        const float v = bottom ? m->v1 : m->v0;
        const float x = right ? m->x1 : m->x0;
        const float y = bottom ? m->y1 : m->y0;
        s_gs_vf[k * 5u + 0u] = u;
        s_gs_vf[k * 5u + 1u] = v;
        s_gs_vf[k * 5u + 2u] = x;
        s_gs_vf[k * 5u + 3u] = y;
        s_gs_vf[k * 5u + 4u] = 0.0f;
        s_gs_vs[k * 5u + 0u] = (int16_t)u;
        s_gs_vs[k * 5u + 1u] = (int16_t)v;
        s_gs_vs[k * 5u + 2u] = (int16_t)x;
        s_gs_vs[k * 5u + 3u] = (int16_t)y;
        s_gs_vs[k * 5u + 4u] = 0;
    }
}

/* The whole display list for one draw; every state the draw depends on is set. */
static uint32_t gs_list(const struct gs_map *m, unsigned prim, unsigned filter, unsigned tex)
{
    const uint32_t t = gs_phys(s_gs_tex[tex]);
    const uint32_t vb = m->s16 ? gs_phys(s_gs_vs) : gs_phys(s_gs_vf);
    const uint32_t words[] = {
        0x9C000000u | (GS_FB_OFFSET & 0x00ffffffu), 0x9D000000u | GS_FB_STRIDE,
        0xD2000003u,                                /* framebuffer 8888 */
        0x9E000000u | (GS_ZB_OFFSET & 0x00ffffffu), 0x9F000000u | GS_FB_STRIDE,
        0x15000000u, 0x16000000u | (GS_FB_STRIDE - 1u) | ((GS_FB_ROWS - 1u) << 10),
        0xD4000000u, 0xD5000000u | (GS_FB_STRIDE - 1u) | ((GS_FB_ROWS - 1u) << 10),
        0x4C000000u, 0x4D000000u,                   /* screen offset 0 */
        0x17000000u, 0x1C000000u, 0x1D000000u, 0x1F000000u, 0x20000000u,
        0x21000000u, 0x22000000u, 0x23000000u, 0x24000000u, 0x25000000u,
        0x27000000u, 0x28000000u,                   /* every per-fragment unit off */
        0xD3000000u,                                /* clear mode off */
        0xE7000001u,                                /* depth write off */
        0xE8000000u, 0xE9000000u,                   /* write every colour and alpha bit */
        0x55ffffffu, 0x580000ffu,                   /* material colour white */
        0x1E000001u,                                /* texture on */
        0xC0000000u,                                /* UV mapping */
        0xC2000000u,                                /* linear layout, one level */
        0xC3000003u,                                /* texture 8888 */
        0xA0000000u | (t & 0x00ffffffu),
        0xA8000000u | ((t >> 8) & 0x000f0000u) | GS_TEX_SIDE,
        0xB8000000u | (GS_TEX_LOG2 << 8) | GS_TEX_LOG2,
        0xC6000000u | s_gs_filter_words[filter],
        0xC7000101u,                                /* clamp u and v */
        0xC8000000u,                                /* level mode auto, bias 0 */
        0xC9000103u,                                /* REPLACE, RGBA */
        0xCA000000u,
        0x483f8000u, 0x493f8000u, 0x4A000000u, 0x4B000000u,
        0xCB000000u,                                /* texture flush */
        0x12000000u | (m->s16 ? GS_VTYPE_S16 : GS_VTYPE_FLOAT),
        0x10000000u | ((vb >> 8) & 0x000f0000u),
        0x01000000u | (vb & 0x00ffffffu),
        0x04000000u | (prim ? (6u << 16) | 2u : (3u << 16) | 6u),
        0x0F000000u, 0x0C000000u,
    };
    const uint32_t n = (uint32_t)(sizeof(words) / sizeof(words[0]));
    for (unsigned i = 0; i < n; i++) {
        s_gs_list[i] = words[i];
    }
    return n;
}

/* One draw: clear, queue, bounded wait, read back the window, then the records. */
static void gs_draw(const struct gs_map *m, unsigned prim, unsigned filter, unsigned tex)
{
    static char name[48];
    static char row[56];
    snprintf(name, sizeof(name), "%s-%s-%s-%s", s_gs_prims[prim], s_gs_filters[filter],
             m->name, s_gs_texs[tex]);
    hle_step(name);
    volatile uint32_t *fb = gs_fb();
    for (unsigned i = 0; i < GS_FB_STRIDE * GS_FB_ROWS; i++) {
        fb[i] = GS_BG;
    }
    __asm__ volatile("sync" ::: "memory");
    gs_vertices(m, prim);
    const uint32_t words = gs_list(m, prim, filter, tex);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gs_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GS_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GS_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GS_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GS_WAIT_POLL_US);
        }
    }
    for (unsigned y = 0; y < GS_WIN_SIDE; y++) {
        for (unsigned x = 0; x < GS_WIN_SIDE; x++) {
            s_gs_win[y * GS_WIN_SIDE + x] =
                fb[(GS_WIN_Y0 + y) * GS_FB_STRIDE + GS_WIN_X0 + x];
        }
    }
    const uint32_t draw[7] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, (uint32_t)idle, (uint32_t)reset_rc, words};
    snprintf(row, sizeof(row), "%s-draw", name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 7);
    for (unsigned y = 0; y < GS_WIN_SIDE; y++) {
        snprintf(row, sizeof(row), "%s-r%02u", name, GS_WIN_Y0 + y);
        hle_record(row, "PASS", GS_WIN_Y0 + y, &s_gs_win[y * GS_WIN_SIDE], GS_WIN_SIDE);
    }
}

static int hle_run(void)
{
    gs_textures();
    for (unsigned m = 0; m < 6u; m++) {
        for (unsigned prim = 0; prim < 2u; prim++) {
            for (unsigned filter = 0; filter < 2u; filter++) {
                for (unsigned tex = 0; tex < 2u; tex++) {
                    gs_draw(&s_gs_maps[m], prim, filter, tex);
                }
            }
        }
    }
    return 1;
}

#endif /* GE_CASE_SAMPLE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_RASTER

/* ==== GE raster cells (PSP-GE-RASTER-001, #343) ====
 * This block is carried byte for byte by tests/fixtures/psp_oracle/probe_ge_sample.c (the PSP
 * side, CASE=ge-raster), tests/native/hle_thread_selftest.c (the software GE side) and
 * src/rt/gpu_sdl3vk/ge_gpu_selftest.inc (the Vulkan side); tools/test_psp_oracle.py pins
 * the copies. Each cell is one display list of project-written
 * command words over generated patterns (no game data). It draws into the 16x4 window
 * x 16..31, y 8..11 of a 64x32 colour buffer at VRAM offset GR_FB_OFFSET whose other pixels
 * are 0 and whose window holds gr_dst() before the list runs. The base state turns every
 * per-fragment unit off and selects a 16x4 texture drawn 1:1 by a through-mode sprite with
 * REPLACE/RGBA, so a sprite's source colour is the texel; a cell's words then change only
 * what it measures. Transform-mode cells (GR_K_FOG, GR_K_XTRI) use identity world and view
 * matrices and a viewport that maps view x, y back to window pixels. The result is the
 * window's 64 pixels (16-bit formats zero-extended). */

#define GR_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GR_ZB_OFFSET 0x00110000u   /* VRAM-relative depth buffer, stride 64 */
#define GR_STRIDE 64u
#define GR_ROWS 32u
#define GR_WX 16u                  /* window x 16..31, y 8..11 */
#define GR_WY 8u
#define GR_WW 16u
#define GR_WH 4u
#define GR_N 64u                   /* pixels in the window, and texels in each texture */
#define GR_LIST_WORDS 256u
#define GR_VTX_WORDS 800u
#define GR_TEX_BYTES 512u          /* room for the largest texture (GR_T_8888W, 320 bytes) */
#define GR_CLUT_BYTES 1024u
#define GR_Z 32768.0f              /* depth of every tested through-mode primitive */
#define GR_RED 0xff0000ffu
#define GR_GREEN 0xff00ff00u

enum { GR_K_SPRITE, GR_K_ZSPRITE, GR_K_TRI, GR_K_WRAP, GR_K_CLEAR, GR_K_FOG, GR_K_XTRI,
       GR_K_LINE, GR_K_POINT };
enum { GR_T_8888, GR_T_5650, GR_T_5551, GR_T_4444, GR_T_CLUT8, GR_T_CLUT4, GR_T_CLUT4W,
       GR_T_8888W, GR_T_COUNT };
enum { GR_D_PATTERN, GR_D_WHITE };

/* kind: what is drawn (GR_K_*); psm: framebuffer format; tex: source texture (GR_T_*);
   dst: window contents before the draw (GR_D_*); arg: the kind's table row, the texture
   buffer width of a GR_K_SPRITE (0: 16) or, for GR_K_FOG, 1 to give every pixel colour vcol;
   vcol: vertex colour (ABGR); w: command words applied after the base state, 0 ends them. */
struct gr_cell {
    const char *name;
    uint8_t kind, psm, tex, dst, arg;
    uint32_t vcol;
    uint32_t w[6];
};

#define GR_CELL_COUNT 189u
static const struct gr_cell gr_cells[GR_CELL_COUNT] = {
    {"b-sa-isa", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000032u}},
    {"b-fix", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0000aau, 0xe040c0ffu, 0xe17f3f01u}},
    {"b-fix-ff", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0000aau, 0xe0ffffffu, 0xe1ffffffu}},
    {"b-dc-sc", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000000u}},
    {"b-idc-isc", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000011u}},
    {"b-da-ida", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000054u}},
    {"b-2sa-2isa", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000076u}},
    {"b-2isa-2sa", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000067u}},
    {"b-2da-2ida", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000098u}},
    {"b-sub-sa-fix", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0001a2u, 0xe1806040u}},
    {"b-rsub-sa-isa", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000232u}},
    {"b-min", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000332u}},
    {"b-max", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000432u}},
    {"b-abs", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000532u}},
    {"b-eq6", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000632u}},
    {"b-eq7", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000732u}},
    {"b-fac11-15", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0000fbu, 0xe0102030u, 0xe1c0b0a0u}},
    {"b565-sa-isa", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000032u}},
    {"b5551-sa-isa", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000032u}},
    {"b4444-sa-isa", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000032u}},
    {"b565-da-ida", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000054u}},
    {"b-2sa-fix0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0000a6u, 0xe1000000u}},
    {"b-2isa-fix0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0000a7u, 0xe1000000u}},
    {"b-2da-fix0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf0000a8u, 0xe1000000u}},
    {"b-ffix-2isa", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf00007au, 0xe0ffffffu}},
    {"b-ffix-2ida", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf00009au, 0xe0ffffffu}},
    {"b5551-da-ida", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000054u}},
    {"b4444-da-ida", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x21000001u, 0xdf000054u}},
    {"at-f0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8000u}},
    {"at-f1", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8001u}},
    {"at-f2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8002u}},
    {"at-f3", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8003u}},
    {"at-f4", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8004u}},
    {"at-f5", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8005u}},
    {"at-f6", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8006u}},
    {"at-f7", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff8007u}},
    {"at-mask", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdb3c3007u}},
    {"at-gt0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x22000001u, 0xdbff0006u}},
    {"ct-never", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x27000001u, 0xd8000000u, 0xd9800000u, 0xda800000u}},
    {"ct-always", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x27000001u, 0xd8000001u, 0xd9800000u, 0xda800000u}},
    {"ct-eq", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x27000001u, 0xd8000002u, 0xd9800000u, 0xda800000u}},
    {"ct-ne", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x27000001u, 0xd8000003u, 0xd9800000u, 0xda800000u}},
    {"ct-eq-mix", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x27000001u, 0xd8000002u, 0xd9004080u, 0xda00c0c0u}},
    {"st-f0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8000u, 0xdd040003u}},
    {"st-f1", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8001u, 0xdd040003u}},
    {"st-f2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8002u, 0xdd040003u}},
    {"st-f3", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8003u, 0xdd040003u}},
    {"st-f4", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8004u, 0xdd040003u}},
    {"st-f5", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8005u, 0xdd040003u}},
    {"st-f6", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8006u, 0xdd040003u}},
    {"st-f7", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8007u, 0xdd040003u}},
    {"st-op0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd000000u}},
    {"st-op1", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd010000u}},
    {"st-op2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd020000u}},
    {"st-op3", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd030000u}},
    {"st-op4", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd040000u}},
    {"st-op5", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd050000u}},
    {"st-op6", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd060000u}},
    {"st-op7", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd070000u}},
    {"st-mask", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcf05002u, 0xdd050002u}},
    {"st4444-incr", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd040000u}},
    {"st4444-decr", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd050000u}},
    {"st4444-repl", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd020000u}},
    {"st4444-lt", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff8004u, 0xdd040003u}},
    {"st5551-incr", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd040000u}},
    {"st5551-decr", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd050000u}},
    {"st5551-repl7f", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff7f01u, 0xdd020000u}},
    {"st5551-inv", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd030000u}},
    {"st565-repl", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff5a01u, 0xdd020000u}},
    {"st565-eq0", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x24000001u, 0xdcff0002u, 0xdd000000u}},
    {"z-f0", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000000u}},
    {"z-f1", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000001u}},
    {"z-f2", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000002u}},
    {"z-f3", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000003u}},
    {"z-f4", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000004u}},
    {"z-f5", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000005u}},
    {"z-f6", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000006u}},
    {"z-f7", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000007u}},
    {"z-lt-st", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000004u, 0x24000001u, 0xdcff0001u, 0xdd040300u}},
    {"z-gt-st", GR_K_ZSPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x23000001u, 0xde000006u, 0x24000001u, 0xdcff6006u, 0xdd040302u}},
    {"tf-mod-rgb", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000000u, 0xca30a0e0u}},
    {"tf-mod-rgb-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010000u, 0xca30a0e0u}},
    {"tf-mod-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000100u, 0xca30a0e0u}},
    {"tf-mod-rgba-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010100u, 0xca30a0e0u}},
    {"tf-dec-rgb", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000001u, 0xca30a0e0u}},
    {"tf-dec-rgb-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010001u, 0xca30a0e0u}},
    {"tf-dec-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000101u, 0xca30a0e0u}},
    {"tf-dec-rgba-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010101u, 0xca30a0e0u}},
    {"tf-bld-rgb", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000002u, 0xca30a0e0u}},
    {"tf-bld-rgb-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010002u, 0xca30a0e0u}},
    {"tf-bld-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000102u, 0xca30a0e0u}},
    {"tf-bld-rgba-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010102u, 0xca30a0e0u}},
    {"tf-rep-rgb", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000003u, 0xca30a0e0u}},
    {"tf-rep-rgb-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010003u, 0xca30a0e0u}},
    {"tf-rep-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000103u, 0xca30a0e0u}},
    {"tf-rep-rgba-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010103u, 0xca30a0e0u}},
    {"tf-add-rgb", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000004u, 0xca30a0e0u}},
    {"tf-add-rgb-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010004u, 0xca30a0e0u}},
    {"tf-add-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9000104u, 0xca30a0e0u}},
    {"tf-add-rgba-x2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc9010104u, 0xca30a0e0u}},
    {"tf-mod-rgba-w", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0xffffffffu, {0xc9000100u}},
    {"tf-mod-rgba-1", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x01010101u, {0xc9000100u}},
    {"tfa-mod-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_WHITE, 0u, 0x9aff7f20u, {0xc9000100u, 0xca30a0e0u, 0x21000001u, 0xdf00002au, 0xe0000000u}},
    {"tfa-dec-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_WHITE, 0u, 0x9aff7f20u, {0xc9000101u, 0xca30a0e0u, 0x21000001u, 0xdf00002au, 0xe0000000u}},
    {"tfa-bld-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_WHITE, 0u, 0x9aff7f20u, {0xc9000102u, 0xca30a0e0u, 0x21000001u, 0xdf00002au, 0xe0000000u}},
    {"tfa-rep-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_WHITE, 0u, 0x9aff7f20u, {0xc9000103u, 0xca30a0e0u, 0x21000001u, 0xdf00002au, 0xe0000000u}},
    {"tfa-add-rgba", GR_K_SPRITE, 3u, GR_T_8888, GR_D_WHITE, 0u, 0x9aff7f20u, {0xc9000104u, 0xca30a0e0u, 0x21000001u, 0xdf00002au, 0xe0000000u}},
    {"tfa-mod-rgb", GR_K_SPRITE, 3u, GR_T_8888, GR_D_WHITE, 0u, 0x9aff7f20u, {0xc9000000u, 0xca30a0e0u, 0x21000001u, 0xdf00002au, 0xe0000000u}},
    {"tx-5650", GR_K_SPRITE, 3u, GR_T_5650, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000000u}},
    {"tx-5551", GR_K_SPRITE, 3u, GR_T_5551, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000001u}},
    {"tx-4444", GR_K_SPRITE, 3u, GR_T_4444, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000002u}},
    {"tx-c8-8888", GR_K_SPRITE, 3u, GR_T_CLUT8, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000005u, 0xc500ff03u}},
    {"tx-c8-sh4", GR_K_SPRITE, 3u, GR_T_CLUT8, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000005u, 0xc5020f13u}},
    {"tx-c8-5551", GR_K_SPRITE, 3u, GR_T_CLUT8, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000005u, 0xc500ff01u}},
    {"tx-c4-4444", GR_K_SPRITE, 3u, GR_T_CLUT4, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000004u, 0xc500ff02u}},
    {"tx-c4-off3", GR_K_SPRITE, 3u, GR_T_CLUT4, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc3000004u, 0xc503ff03u}},
    {"tx-c4-bw48", GR_K_SPRITE, 3u, GR_T_CLUT4W, GR_D_PATTERN, 48u, 0x9aff7f20u, {0xc3000004u, 0xc500ff02u}},
    {"tx-c4-bw64", GR_K_SPRITE, 3u, GR_T_CLUT4W, GR_D_PATTERN, 64u, 0x9aff7f20u, {0xc3000004u, 0xc500ff02u}},
    {"tx-8888-bw20", GR_K_SPRITE, 3u, GR_T_8888W, GR_D_PATTERN, 20u, 0x9aff7f20u, {0u}},
    {"tx-c8-bw24", GR_K_SPRITE, 3u, GR_T_8888W, GR_D_PATTERN, 24u, 0x9aff7f20u, {0xc3000005u, 0xc500ff03u}},
    {"wr-c-neg", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc7000101u}},
    {"wr-w-neg", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc7000000u}},
    {"wr-uw-vc", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc7000100u}},
    {"wr-c-big", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0x9aff7f20u, {0xc7000101u}},
    {"wr-w-big", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0x9aff7f20u, {0xc7000000u}},
    {"wr-w-min4", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 2u, 0x9aff7f20u, {0xc7000000u}},
    {"wr-w-neg-lin", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc7000000u, 0xc6000101u}},
    {"wr-c-neg-lin", GR_K_WRAP, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xc7000101u, 0xc6000101u}},
    {"e-tri0", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri1", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri2", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 2u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri3", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 3u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri4", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 4u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri5", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 5u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri6", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 6u, 0x9aff7f20u, {0x1e000000u}},
    {"e-tri7", GR_K_TRI, 3u, GR_T_8888, GR_D_PATTERN, 7u, 0x9aff7f20u, {0x1e000000u}},
    {"e-line0", GR_K_LINE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u}},
    {"e-line1", GR_K_LINE, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0x9aff7f20u, {0x1e000000u}},
    {"e-line2", GR_K_LINE, 3u, GR_T_8888, GR_D_PATTERN, 2u, 0x9aff7f20u, {0x1e000000u}},
    {"e-line3", GR_K_LINE, 3u, GR_T_8888, GR_D_PATTERN, 3u, 0x9aff7f20u, {0x1e000000u}},
    {"e-points", GR_K_POINT, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u}},
    {"fmt-565", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0u}},
    {"fmt-5551", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0u}},
    {"fmt-4444", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0u}},
    {"dth-565", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x20000001u}},
    {"dth-5551", GR_K_SPRITE, 1u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x20000001u}},
    {"dth-4444", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x20000001u}},
    {"dth-8888", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x20000001u}},
    {"dth-565-b", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x20000001u, 0x21000001u, 0xdf000032u}},
    {"msk-8888", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xe80f55f0u, 0xe90000c3u}},
    {"msk-565", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xe8f0f0f0u}},
    {"msk-4444", GR_K_SPRITE, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xe8000f0fu, 0xe90000f0u}},
    {"msk-8888-st", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0xe9000f0fu, 0x24000001u, 0xdcff5a01u, 0xdd020000u}},
    {"lo-0", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000000u}},
    {"lo-1", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000001u}},
    {"lo-2", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000002u}},
    {"lo-3", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000003u}},
    {"lo-4", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000004u}},
    {"lo-5", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000005u}},
    {"lo-6", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000006u}},
    {"lo-7", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000007u}},
    {"lo-8", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000008u}},
    {"lo-9", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000009u}},
    {"lo-10", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe600000au}},
    {"lo-11", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe600000bu}},
    {"lo-12", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe600000cu}},
    {"lo-13", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe600000du}},
    {"lo-14", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe600000eu}},
    {"lo-15", GR_K_SPRITE, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe600000fu}},
    {"lo-565-xor", GR_K_SPRITE, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x28000001u, 0xe6000006u}},
    {"clr-c", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000101u}},
    {"clr-a", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000201u}},
    {"clr-ca", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000301u}},
    {"clr-ca-msk", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000301u, 0xe80f55f0u, 0xe90000c3u}},
    {"clr-ca-dth565", GR_K_CLEAR, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000301u, 0x20000001u}},
    {"clr-ca-dth8888", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000301u, 0x20000001u}},
    {"clr-c-565", GR_K_CLEAR, 0u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000101u}},
    {"clr-ca-blend", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000301u, 0x21000001u, 0xdf000032u}},
    {"clr-ca-atest", GR_K_CLEAR, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000301u, 0x22000001u, 0xdb000000u}},
    {"clr-a-4444", GR_K_CLEAR, 2u, GR_T_8888, GR_D_PATTERN, 0u, 0x5ac3a50fu, {0xd3000201u}},
    {"xf-tri", GR_K_XTRI, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u}},
    {"xf-plain", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u}},
    {"fog-a", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u, 0x1f000001u, 0xcf8040c0u, 0xcdc08000u, 0xce3c9249u}},
    {"fog-b", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u, 0x1f000001u, 0xcf0080ffu, 0xcd000000u, 0xce3c8080u}},
    {"fog-c", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 0u, 0x9aff7f20u, {0x1e000000u, 0x1f000001u, 0xcfffffffu, 0xcd3f0000u, 0xce3c8000u}},
    {"fog-k0-b", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0xff000000u, {0x1e000000u, 0x1f000001u, 0xcfffffffu, 0xcd000000u, 0xce3c8080u}},
    {"fog-k0-c", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0xff000000u, {0x1e000000u, 0x1f000001u, 0xcfffffffu, 0xcd3f0000u, 0xce3c8000u}},
    {"fog-k1-b", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0xffffffffu, {0x1e000000u, 0x1f000001u, 0xcf000000u, 0xcd000000u, 0xce3c8080u}},
    {"fog-k1-c", GR_K_FOG, 3u, GR_T_8888, GR_D_PATTERN, 1u, 0xffffffffu, {0x1e000000u, 0x1f000001u, 0xcf000000u, 0xcd3f0000u, 0xce3c8000u}},
};

/* GR_K_WRAP texture rectangles: u0, v0 at the left/top edge, u1, v1 at the right/bottom. */
static const float gr_wrap_uv[3][4] = {
    {-8.0f, -2.0f, 8.0f, 2.0f}, {12.0f, 3.0f, 28.0f, 7.0f}, {-16.0f, -4.0f, 48.0f, 12.0f},
};

/* GR_K_TRI: two flat triangles (red, then green), x/y relative to the window origin. */
static const float gr_tris[8][12] = {
    {0.0f, 0.0f, 16.0f, 0.0f, 0.0f, 4.0f, 16.0f, 0.0f, 16.0f, 4.0f, 0.0f, 4.0f},
    {0.5f, 0.5f, 15.5f, 0.5f, 0.5f, 3.5f, 15.5f, 0.5f, 15.5f, 3.5f, 0.5f, 3.5f},
    {0.25f, 0.25f, 15.75f, 0.25f, 0.25f, 3.75f, 15.75f, 0.25f, 15.75f, 3.75f, 0.25f, 3.75f},
    {0.96875f, 0.96875f, 15.03125f, 0.03125f, 2.03125f, 3.03125f,
     8.53125f, 1.46875f, 15.96875f, 3.96875f, 4.46875f, 3.53125f},
    {0.0f, 0.5f, 16.0f, 1.0f, 0.0f, 1.5f, 0.0f, 2.25f, 16.0f, 2.0f, 16.0f, 3.75f},
    {0.0f, 0.0f, 7.5f, 0.0f, 7.5f, 4.0f, 7.5f, 0.0f, 16.0f, 4.0f, 7.5f, 4.0f},
    {0.0f, 2.0f, 8.0f, 0.0f, 16.0f, 2.0f, 0.0f, 2.0f, 16.0f, 2.0f, 8.0f, 4.0f},
    {0.0f, 0.0f, 0.0f, 4.0f, 16.0f, 0.0f, 16.0f, 0.0f, 0.0f, 4.0f, 16.0f, 4.0f},
};

/* GR_K_LINE: two lines (red, then green), x/y of both ends relative to the window origin. */
static const float gr_lines[4][8] = {
    {0.0f, 0.0f, 16.0f, 0.0f, 0.5f, 2.5f, 15.5f, 2.5f},
    {0.0f, 0.0f, 15.0f, 3.0f, 2.0f, 3.5f, 13.0f, 0.5f},
    {3.25f, 0.0f, 3.25f, 4.0f, 10.75f, 0.5f, 12.5f, 3.75f},
    {15.5f, 3.0f, 0.25f, 0.5f, 12.0f, 3.75f, 9.5f, 0.25f},
};

/* GR_K_POINT: eight points, alternately red and green. */
static const float gr_points[16] = {
    0.0f, 0.0f, 2.5f, 0.0f, 4.25f, 1.0f, 6.75f, 1.5f,
    8.0f, 2.0f, 10.5f, 2.5f, 12.375f, 3.0f, 14.625f, 3.625f,
};

/* Pattern byte `i` of stream `seed`: in every stream eight indices carry the edge values,
   the rest a fixed integer hash. */
static uint8_t gr_byte(uint32_t seed, uint32_t i)
{
    static const uint8_t edge[8] = {0x00u, 0xffu, 0x01u, 0xfeu, 0x7fu, 0x80u, 0x40u, 0xc0u};
    const uint32_t slot = (i * 5u + seed * 11u) & 63u;
    if (slot < 8u) {
        return edge[slot];
    }
    uint32_t x = seed * 0x9e3779b9u + i * 0x85ebca6bu + 0x165667b1u;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    x *= 0x297a2d39u;
    x ^= x >> 15;
    return (uint8_t)(x >> 24);
}

/* An ABGR word from streams seed .. seed + 3 (R, G, B, A). */
static uint32_t gr_rgba(uint32_t seed, uint32_t i)
{
    return (uint32_t)gr_byte(seed, i) | ((uint32_t)gr_byte(seed + 1u, i) << 8) |
           ((uint32_t)gr_byte(seed + 2u, i) << 16) | ((uint32_t)gr_byte(seed + 3u, i) << 24);
}

/* Window pixel i before the draw, in the cell's framebuffer format. */
static uint32_t gr_dst(const struct gr_cell *c, uint32_t i)
{
    if (c->dst == GR_D_WHITE) {
        return c->psm == 3u ? 0xffffffffu : 0xffffu;
    }
    if (c->psm == 3u) {
        return gr_rgba(5u, i);
    }
    return (uint32_t)gr_byte(9u, i) | ((uint32_t)gr_byte(10u, i) << 8);
}

/* GR_K_ZSPRITE: the depth window pixel i holds before the tested z = 0x8000 sprite. */
static uint32_t gr_depth(uint32_t i)
{
    static const uint16_t near_ref[8] = {0x8000u, 0x7fffu, 0x8001u, 0x0000u,
                                         0xffffu, 0x7ffeu, 0x8002u, 0x8000u};
    if ((i & 3u) == 0u) {
        return near_ref[(i >> 2) & 7u];
    }
    return ((uint32_t)gr_byte(40u, i) << 8) | gr_byte(41u, i);
}

/* Texture t's bytes (16x4 texels at buffer width 16; GR_T_CLUT4W and GR_T_8888W carry 128
   and 320 bytes for wider buffers); returns the byte count. */
static uint32_t gr_texture(uint32_t t, uint8_t *out)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < GR_N; i++) {
        if (t == GR_T_8888) {
            const uint32_t v = gr_rgba(1u, i);
            for (uint32_t b = 0; b < 4u; b++) {
                out[n++] = (uint8_t)(v >> (8u * b));
            }
        } else if (t == GR_T_CLUT8) {
            out[n++] = gr_byte(13u, i);
        } else if (t == GR_T_CLUT4) {
            if (i < GR_N / 2u) {
                out[n++] = gr_byte(18u, i);
            }
        } else if (t == GR_T_CLUT4W) {
            out[n++] = gr_byte(44u, i);
            out[n++] = gr_byte(45u, i);
        } else if (t == GR_T_8888W) {
            for (uint32_t b = 0; b < 5u; b++) {
                out[n++] = gr_byte(46u + b, i);
            }
        } else {
            out[n++] = gr_byte(21u + t, i);
            out[n++] = gr_byte(25u + t, i);
        }
    }
    return n;
}

/* The CLUT the CLUT8/CLUT4 cells load: 256 8888 entries (512 16-bit ones). */
static void gr_clut(uint8_t *out)
{
    for (uint32_t k = 0; k < GR_CLUT_BYTES / 4u; k++) {
        const uint32_t v = gr_rgba(30u, k);
        for (uint32_t b = 0; b < 4u; b++) {
            out[k * 4u + b] = (uint8_t)(v >> (8u * b));
        }
    }
}

static uint32_t gr_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* One through-mode vertex: float u, v; 8888 colour; float x, y, z (vertex type 0x80019f). */
static uint32_t gr_tvtx(uint32_t *out, float u, float v, uint32_t col, float x, float y, float z)
{
    out[0] = gr_fbits(u);
    out[1] = gr_fbits(v);
    out[2] = col;
    out[3] = gr_fbits(x);
    out[4] = gr_fbits(y);
    out[5] = gr_fbits(z);
    return 6u;
}

/* One transform-mode vertex: 8888 colour; float x, y, z (vertex type 0x19c). The x, y
   given in window pixels become the view-space x, y that the GR_K_FOG viewport maps back
   to those pixels: x = 32 + 32 * X and y = 16 + 16 * Y on the 64x32 buffer. */
static uint32_t gr_xvtx(uint32_t *out, uint32_t col, float x, float y, float z)
{
    out[0] = col;
    out[1] = gr_fbits((x - 32.0f) / 32.0f);
    out[2] = gr_fbits((y - 16.0f) / 16.0f);
    out[3] = gr_fbits(z);
    return 4u;
}

/* The cell's vertex words; returns the count. */
static uint32_t gr_vertices(const struct gr_cell *c, uint32_t *out)
{
    const float x0 = (float)GR_WX, y0 = (float)GR_WY;
    const float x1 = x0 + (float)GR_WW, y1 = y0 + (float)GR_WH;
    uint32_t n = 0;
    if (c->kind == GR_K_ZSPRITE || c->kind == GR_K_FOG) {
        /* One 1x1 sprite per window pixel: a depth in clear mode, or a colour at view z = i. */
        for (uint32_t i = 0; i < GR_N; i++) {
            const float x = x0 + (float)(i % GR_WW), y = y0 + (float)(i / GR_WW);
            if (c->kind == GR_K_ZSPRITE) {
                const float z = (float)gr_depth(i);
                n += gr_tvtx(out + n, 0.0f, 0.0f, 0u, x, y, z);
                n += gr_tvtx(out + n, 0.0f, 0.0f, 0u, x + 1.0f, y + 1.0f, z);
            } else {
                const uint32_t col = c->arg == 1u ? c->vcol : gr_rgba(1u, i);
                n += gr_xvtx(out + n, col, x, y, (float)i);
                n += gr_xvtx(out + n, col, x + 1.0f, y + 1.0f, (float)i);
            }
        }
    }
    if (c->kind == GR_K_TRI || c->kind == GR_K_XTRI) {
        for (uint32_t k = 0; k < 6u; k++) {
            const uint32_t col = k < 3u ? GR_RED : GR_GREEN;
            const float x = x0 + gr_tris[c->arg][2u * k], y = y0 + gr_tris[c->arg][2u * k + 1u];
            n += c->kind == GR_K_TRI ? gr_tvtx(out + n, 0.0f, 0.0f, col, x, y, GR_Z)
                                     : gr_xvtx(out + n, col, x, y, 0.0f);
        }
    } else if (c->kind == GR_K_LINE) {
        for (uint32_t k = 0; k < 4u; k++) {
            n += gr_tvtx(out + n, 0.0f, 0.0f, k < 2u ? GR_RED : GR_GREEN,
                         x0 + gr_lines[c->arg][2u * k], y0 + gr_lines[c->arg][2u * k + 1u], GR_Z);
        }
    } else if (c->kind == GR_K_POINT) {
        for (uint32_t k = 0; k < 8u; k++) {
            n += gr_tvtx(out + n, 0.0f, 0.0f, (k & 1u) ? GR_GREEN : GR_RED,
                         x0 + gr_points[2u * k], y0 + gr_points[2u * k + 1u], GR_Z);
        }
    } else if (c->kind == GR_K_WRAP) {
        const float *uv = gr_wrap_uv[c->arg];
        n += gr_tvtx(out + n, uv[0], uv[1], c->vcol, x0, y0, GR_Z);
        n += gr_tvtx(out + n, uv[2], uv[3], c->vcol, x1, y1, GR_Z);
    } else if (c->kind != GR_K_FOG) {
        n += gr_tvtx(out + n, 0.0f, 0.0f, c->vcol, x0, y0, GR_Z);
        n += gr_tvtx(out + n, (float)GR_WW, (float)GR_WH, c->vcol, x1, y1, GR_Z);
    }
    return n;
}

/* The cell's display list for vertex words at `vtx`, texture t at tex[t] and the CLUT at
   `clut` (physical addresses); returns the word count. Every state the draw reads is set. */
static uint32_t gr_list(const struct gr_cell *c, uint32_t vtx, const uint32_t *tex, uint32_t clut,
                        uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    static const float ident43[12] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    /* Clip z = 0 and w = 1 for every vertex, so the view z only feeds fog. */
    static const float proj[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                   0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const uint32_t t = tex[c->tex];
    const uint32_t full = (GR_STRIDE - 1u) | ((GR_ROWS - 1u) << 10);
    uint32_t n = 0;
#define GR_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GR_W(0x10, (vtx >> 8) & 0x000f0000u);
    GR_W(0x9c, GR_FB_OFFSET);
    GR_W(0x9d, GR_STRIDE);
    GR_W(0xd2, c->psm);
    GR_W(0x9e, GR_ZB_OFFSET);
    GR_W(0x9f, GR_STRIDE);
    GR_W(0x15, 0);
    GR_W(0x16, full);
    GR_W(0xd4, 0);
    GR_W(0xd5, full);
    GR_W(0x4c, 0);
    GR_W(0x4d, 0);
    GR_W(0xd6, 0);
    GR_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GR_W(off_units[i], 0);
    }
    GR_W(0x50, 0);              /* flat shading */
    GR_W(0xd3, 0);              /* clear mode off */
    GR_W(0xe7, 1);              /* depth writes off */
    GR_W(0xe8, 0);
    GR_W(0xe9, 0);
    GR_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GR_W(0xd8, 1);              /* colour test ALWAYS */
    GR_W(0xd9, 0);
    GR_W(0xda, 0);
    GR_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GR_W(0xdd, 0);              /* KEEP, KEEP, KEEP */
    GR_W(0xde, 1);              /* depth test ALWAYS */
    GR_W(0xdf, 0x32u);
    GR_W(0xe0, 0);
    GR_W(0xe1, 0);
    GR_W(0xe6, 3);              /* logic op COPY */
    GR_W(0xe2, 0x1d0cu);        /* the PSP SDK default dither matrix */
    GR_W(0xe3, 0xf3e2u);
    GR_W(0xe4, 0x0c1du);
    GR_W(0xe5, 0xe2f3u);
    GR_W(0xcf, 0);
    GR_W(0xcd, 0);
    GR_W(0xce, 0);
    GR_W(0x55, 0xffffffu);
    GR_W(0x58, 0xffu);
    GR_W(0x1e, 1);              /* texture on: UV, linear, one level, 8888 */
    GR_W(0xc0, 0);
    GR_W(0xc2, 0);
    GR_W(0xc3, 3);
    GR_W(0xa0, t);
    GR_W(0xa8, ((t >> 8) & 0x000f0000u) | (c->kind == GR_K_SPRITE && c->arg ? c->arg : GR_WW));
    GR_W(0xb8, (2u << 8) | 4u); /* 16x4 */
    GR_W(0xc6, 0);              /* nearest */
    GR_W(0xc7, 0x101u);         /* clamp u and v */
    GR_W(0xc8, 0);
    GR_W(0xc9, 0x103u);         /* REPLACE, RGBA */
    GR_W(0xca, 0);
    GR_W(0x48, gr_fbits(1.0f) >> 8);
    GR_W(0x49, gr_fbits(1.0f) >> 8);
    GR_W(0x4a, 0);
    GR_W(0x4b, 0);
    if (c->tex == GR_T_CLUT8 || c->tex == GR_T_CLUT4 || c->tex == GR_T_CLUT4W ||
        c->tex == GR_T_8888W) {
        GR_W(0xb0, clut);
        GR_W(0xb1, (clut >> 8) & 0x000f0000u);
        GR_W(0xc5, 0x00ff03u);
        GR_W(0xc4, GR_CLUT_BYTES / 32u);
    }
    GR_W(0xcb, 0);              /* texture flush */
    GR_W(0x12, 0x0080019fu);    /* through, float uv, 8888 colour, float position */
    GR_W(0x01, vtx);
    if (c->kind == GR_K_ZSPRITE) {
        GR_W(0xe7, 0);
        GR_W(0xd3, 0x401u);     /* clear mode, depth only: one 1x1 sprite per pixel */
        GR_W(0x04, (6u << 16) | (2u * GR_N));
        GR_W(0xd3, 0);
        GR_W(0xe7, 1);
        GR_W(0x01, vtx + 2u * GR_N * 24u);
    }
    for (uint32_t i = 0; i < 6u && c->w[i] != 0u; i++) {
        out[n++] = c->w[i];
    }
    if (c->kind == GR_K_FOG || c->kind == GR_K_XTRI) {
        GR_W(0x3a, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            GR_W(0x3b, gr_fbits(ident43[i]) >> 8);
        }
        GR_W(0x3c, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            GR_W(0x3d, gr_fbits(ident43[i]) >> 8);
        }
        GR_W(0x3e, 0);
        for (uint32_t i = 0; i < 16u; i++) {
            GR_W(0x3f, gr_fbits(proj[i]) >> 8);
        }
        GR_W(0x42, gr_fbits(32.0f) >> 8);   /* viewport: x = 32 + 32 X, y = 16 + 16 Y */
        GR_W(0x43, gr_fbits(16.0f) >> 8);
        GR_W(0x44, 0);
        GR_W(0x45, gr_fbits(2048.0f) >> 8);
        GR_W(0x46, gr_fbits(2048.0f) >> 8);
        GR_W(0x47, gr_fbits(32768.0f) >> 8);
        GR_W(0x4c, (2048u - 32u) << 4);
        GR_W(0x4d, (2048u - 16u) << 4);
        GR_W(0x12, 0x0000019cu);  /* transform, 8888 colour, float position */
        if (c->kind == GR_K_FOG) {
            GR_W(0x04, (6u << 16) | (2u * GR_N));
        } else {
            GR_W(0x04, (3u << 16) | 6u);
        }
    } else if (c->kind == GR_K_TRI) {
        GR_W(0x04, (3u << 16) | 6u);
    } else if (c->kind == GR_K_LINE) {
        GR_W(0x04, (1u << 16) | 4u);
    } else if (c->kind == GR_K_POINT) {
        GR_W(0x04, 8u);
    } else {
        GR_W(0x04, (6u << 16) | 2u);
    }
    GR_W(0x0f, 0);
    GR_W(0x0c, 0);
#undef GR_W
    return n;
}

/* FNV-1a 64 over the window's 64 result words, each little-endian. */
static uint64_t gr_digest(const uint32_t *px)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GR_N; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            h ^= (px[i] >> (8u * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}
/* ==== end of the GE raster cells ==== */

#define GR_WAIT_POLLS 5000u         /* 5000 x 100 us: a half-second bound per draw */
#define GR_WAIT_POLL_US 100u

static uint8_t s_gr_tex[GR_T_COUNT][GR_TEX_BYTES] __attribute__((aligned(64)));
static uint8_t s_gr_clut[GR_CLUT_BYTES] __attribute__((aligned(64)));
static uint32_t s_gr_list[GR_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gr_vtx[GR_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_gr_win[GR_N];

static uint32_t gr_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the 8 KiB colour block at VRAM offset GR_FB_OFFSET. */
static uintptr_t gr_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (uintptr_t)((vram | 0x40000000u) + GR_FB_OFFSET);
}

/* One cell: clear the block, write the window's destination pattern, queue the list, wait
   (bounded), read the window back, then the records: `<cell>-draw` (the GE wait outcome and
   the window digest) and one `<cell>-rN` record per window row. */
static void gr_draw(const struct gr_cell *c, const uint32_t *tex, uint32_t clut)
{
    static char row[64];
    hle_step(c->name);
    volatile uint32_t *fb32 = (volatile uint32_t *)gr_fb();
    volatile uint16_t *fb16 = (volatile uint16_t *)gr_fb();
    for (unsigned i = 0; i < GR_STRIDE * GR_ROWS; i++) {
        fb32[i] = 0u;
    }
    for (uint32_t i = 0; i < GR_N; i++) {
        const uint32_t at = (GR_WY + i / GR_WW) * GR_STRIDE + GR_WX + i % GR_WW;
        if (c->psm == 3u) {
            fb32[at] = gr_dst(c, i);
        } else {
            fb16[at] = (uint16_t)gr_dst(c, i);
        }
    }
    __asm__ volatile("sync" ::: "memory");
    (void)gr_vertices(c, s_gr_vtx);
    const uint32_t words = gr_list(c, gr_phys(s_gr_vtx), tex, clut, s_gr_list);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gr_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GR_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GR_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GR_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GR_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GR_N; i++) {
        const uint32_t at = (GR_WY + i / GR_WW) * GR_STRIDE + GR_WX + i % GR_WW;
        s_gr_win[i] = c->psm == 3u ? fb32[at] : (uint32_t)fb16[at];
    }
    const uint64_t digest = gr_digest(s_gr_win);
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, (uint32_t)idle, (uint32_t)reset_rc, words,
                              (uint32_t)digest, (uint32_t)(digest >> 32)};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 9);
    for (uint32_t y = 0; y < GR_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", c->name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_gr_win[y * GR_WW], GR_WW);
    }
}

/* A refused launch (gs_scanout_refusal): every cell's records as SKIP, with their usual word
   counts (all 0) and `refusal` as the result. */
static void gr_refuse(uint32_t refusal)
{
    static char row[64];
    static const uint32_t zero[GR_WW];
    for (uint32_t i = 0; i < GR_CELL_COUNT; i++) {
        snprintf(row, sizeof(row), "%s-draw", gr_cells[i].name);
        hle_record(row, "SKIP", refusal, zero, 9);
        for (uint32_t y = 0; y < GR_WH; y++) {
            snprintf(row, sizeof(row), "%s-r%u", gr_cells[i].name, (unsigned int)y);
            hle_record(row, "SKIP", refusal, zero, GR_WW);
        }
    }
}

static int hle_run(void)
{
    const uint32_t refusal = gs_scanout_refusal();
    if (refusal != 0u) {
        gr_refuse(refusal);
        return 1;
    }
    uint32_t tex[GR_T_COUNT];
    for (uint32_t t = 0; t < GR_T_COUNT; t++) {
        (void)gr_texture(t, s_gr_tex[t]);
        tex[t] = gr_phys(s_gr_tex[t]);
    }
    gr_clut(s_gr_clut);
    for (uint32_t i = 0; i < GR_CELL_COUNT; i++) {
        gr_draw(&gr_cells[i], tex, gr_phys(s_gr_clut));
    }
    return 1;
}

#endif /* GE_CASE_RASTER */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_THROUGH_Z

/* ==== GE through-mode depth cells (PSP-GE-THROUGHZ-001) ====
 * What the GE does with a through-mode vertex z outside 0..65535, a fraction, an infinity or a
 * NaN: clamp, wrap, truncate or drop the draw. Each cell is one display list of project-written
 * command words (no game data): through mode (vertex type bit 23), float positions, 8888 vertex
 * colour, no texture, one 16x16 flat sprite of colour GTZ_COLOUR over x 16..31, y 8..23, both
 * vertices at the cell's z, with the depth test on with function ALWAYS and depth writes on;
 * every other per-fragment unit is off, as in ge-rtt. The depth range words keep the
 * ge-rtt/ge-raster values (0xd6 = 0, 0xd7 = 0xffff).
 *
 * Layout: a 64x32 5650 colour buffer at VRAM offset GTZ_FB_OFFSET and a 64x32 16-bit depth buffer
 * at GTZ_ZB_OFFSET, both stride 64. Before every cell the CPU clears the colour block to 0 and
 * fills every depth word with GTZ_ZCLEAR (0x1234) through the uncached VRAM mirror, then `sync`
 * and a data-cache write-back.
 *
 * What the case leaves behind: both buffers lie in VRAM 0x110000..0x120fff, in the block
 * ge-raster-bounds and ge-depth-bounds use, above the frame buffer seen in the XMB context. The
 * case copies those 0x11000 bytes to its own RAM before the first cell and writes them back
 * after the last, then counts the words that differ (`vram-restore`). Every list is queued with a
 * GE context (PspGeListArgs), so the GE driver restores the GE state after a list that ends, as
 * in those cases. Until the 2026-11-20 change the colour buffer was at 0x100000 (inside an XMB
 * frame buffer), the lists were queued without a context and nothing was restored. The restore
 * does not make the XMB context safe: the XMB keeps live data in 0x110000..0x13ffff and may read
 * it while the case has it filled (#3343), so the case draws only when no framebuffer is scanned
 * out (gs_scanout_refusal: the game context; its measured runs were in the XMB context, before
 * that rule), and a refused launch records every record SKIP with the refusal value as its result.
 *
 * Where the depth words are: the GE keeps the depth of pixel index k at the 16-bit word index
 * k ^ 0x1020 of the buffer (byte offset XOR 0x2040: PSP-VRAM-MIRROR-001, and PSP-GE-RASTER-004's
 * ctl-zbw512-zx read it so through the plain uncached mirror in the XMB context), so this
 * buffer's words lie at VRAM 0x112000..0x112fff. GTZ_ZWORD maps an index; the fill, the scan and
 * every depth read go through it. The first hardware run of this case (2026-11-10, boot 180)
 * filled and scanned the words at the plain index and saw none change. Besides the depth words
 * at the sprite's positions, each cell counts every depth word of the buffer that is no longer
 * 0x1234 and records the lowest and highest of them. The infinity and NaN cells come last.
 *
 * Records per cell: `<cell>-draw` (16 words: the GE wait outcome as ge-rtt (qid, list state,
 * draw state, elapsed us, idle, reset result), the list length, the z bits, the number of colour
 * pixels in the block that are not 0, the colour at the sprite's centre (24, 16), the number of
 * changed depth words, the lowest and highest changed word (0xffffffff and 0 when none), the
 * index of the first changed word (0xffffffff when none), and the depth words at the sprite's
 * first pixel (16, 8) and its centre), then `<cell>-z` (the depth words of row y 16, x 16..31,
 * zero-extended). Last, `vram-restore` (2 words: the 32-bit words written back and how many of
 * them then read differently from the saved copy). */

#define GTZ_FB_OFFSET 0x00120000u   /* VRAM-relative 5650 colour buffer, stride 64, 32 rows */
#define GTZ_ZB_OFFSET 0x00110000u   /* VRAM-relative 16-bit depth buffer, stride 64, 32 rows */
#define GTZ_SAVE_OFFSET 0x00110000u /* the saved block: the depth words under either address rule */
#define GTZ_SAVE_WORDS (0x00011000u / 4u)   /* 0x110000..0x120fff, both buffers, as 32-bit words */
#define GTZ_STRIDE 64u
#define GTZ_ROWS 32u
#define GTZ_PIXELS (GTZ_STRIDE * GTZ_ROWS)
#define GTZ_X0 16u                  /* sprite x 16..31, y 8..23 */
#define GTZ_Y0 8u
#define GTZ_SIDE 16u
#define GTZ_CENTRE ((GTZ_Y0 + GTZ_SIDE / 2u) * GTZ_STRIDE + GTZ_X0 + GTZ_SIDE / 2u)
#define GTZ_ZCLEAR 0x1234u
#define GTZ_ZWORD(k) ((k) ^ 0x1020u)    /* the 16-bit word that holds pixel index k's depth */
#define GTZ_COLOUR 0xff00ff00u      /* ABGR green: 5650 0x07e0 */
#define GTZ_LIST_WORDS 96u
#define GTZ_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per draw */
#define GTZ_WAIT_POLL_US 100u

struct gtz_cell {
    const char *name;
    uint32_t zbits;             /* the vertex z, as float bits */
};

#define GTZ_CELL_COUNT 11u
static const struct gtz_cell gtz_cells[GTZ_CELL_COUNT] = {
    {"zm1", 0xbf800000u},       /* -1.0 */
    {"zm0p5", 0xbf000000u},     /* -0.5 */
    {"z0", 0x00000000u},        /* 0.0 */
    {"z0p5", 0x3f000000u},      /* 0.5 */
    {"z1p5", 0x3fc00000u},      /* 1.5 */
    {"z65535", 0x477fff00u},    /* 65535.0 */
    {"z65535p5", 0x477fff80u},  /* 65535.5 */
    {"z65536", 0x47800000u},    /* 65536.0 */
    {"z70000", 0x4788b800u},    /* 70000.0 */
    {"zinf", 0x7f800000u},      /* +infinity */
    {"znan", 0x7fc00000u},      /* quiet NaN */
};
_Static_assert(sizeof(gtz_cells) / sizeof(gtz_cells[0]) == GTZ_CELL_COUNT, "GTZ_CELL_COUNT");

static uint32_t s_gtz_vtx[8] __attribute__((aligned(64)));
static uint32_t s_gtz_list[GTZ_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gtz_row[GTZ_SIDE];
static uint32_t s_gtz_save[GTZ_SAVE_WORDS];
static PspGeContext s_gtz_ctx;

static uint32_t gtz_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t gtz_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the VRAM block at `offset`. */
static uintptr_t gtz_mirror(uint32_t offset)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (uintptr_t)((vram | 0x40000000u) + offset);
}

/* Colour block 0, every depth word GTZ_ZCLEAR, through the uncached mirror. */
static void gtz_prepare(void)
{
    volatile uint16_t *fb = (volatile uint16_t *)gtz_mirror(GTZ_FB_OFFSET);
    volatile uint16_t *zb = (volatile uint16_t *)gtz_mirror(GTZ_ZB_OFFSET);
    for (uint32_t i = 0; i < GTZ_PIXELS; i++) {
        fb[i] = 0u;
        zb[GTZ_ZWORD(i)] = (uint16_t)GTZ_ZCLEAR;
    }
    __asm__ volatile("sync" ::: "memory");
}

/* The sprite's two vertices (colour, x, y, z), both at z. */
static void gtz_vertices(uint32_t zbits)
{
    s_gtz_vtx[0] = GTZ_COLOUR;
    s_gtz_vtx[1] = gtz_fbits((float)GTZ_X0);
    s_gtz_vtx[2] = gtz_fbits((float)GTZ_Y0);
    s_gtz_vtx[3] = zbits;
    s_gtz_vtx[4] = GTZ_COLOUR;
    s_gtz_vtx[5] = gtz_fbits((float)(GTZ_X0 + GTZ_SIDE));
    s_gtz_vtx[6] = gtz_fbits((float)(GTZ_Y0 + GTZ_SIDE));
    s_gtz_vtx[7] = zbits;
}

/* The cell's display list; returns the word count. The state words are ge-rtt's, with the
   colour buffer 5650, the depth test on with ALWAYS and depth writes on. */
static uint32_t gtz_list(uint32_t vtx, uint32_t *out)
{
    static const uint8_t off_units[11] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x24u, 0x25u, 0x27u, 0x28u};
    const uint32_t full = (GTZ_STRIDE - 1u) | ((GTZ_ROWS - 1u) << 10);
    uint32_t n = 0;
#define GTZ_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GTZ_W(0x10, (vtx >> 8) & 0x000f0000u);
    GTZ_W(0x9c, GTZ_FB_OFFSET);
    GTZ_W(0x9d, GTZ_STRIDE);
    GTZ_W(0xd2, 0u);            /* 5650 */
    GTZ_W(0x9e, GTZ_ZB_OFFSET);
    GTZ_W(0x9f, GTZ_STRIDE);
    GTZ_W(0x15, 0);
    GTZ_W(0x16, full);
    GTZ_W(0xd4, 0);
    GTZ_W(0xd5, full);
    GTZ_W(0xd6, 0);
    GTZ_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 11u; i++) {
        GTZ_W(off_units[i], 0); /* lighting, culling, texturing, fog, dither, blending, tests */
    }
    GTZ_W(0x23, 1);             /* depth test on */
    GTZ_W(0xde, 1);             /* depth test ALWAYS */
    GTZ_W(0xe7, 0);             /* depth writes on */
    GTZ_W(0x1e, 0);             /* texture off */
    GTZ_W(0x50, 0);             /* flat shading */
    GTZ_W(0xd3, 0);             /* clear mode off */
    GTZ_W(0xe8, 0);
    GTZ_W(0xe9, 0);
    GTZ_W(0xdb, 0x00ff0001u);   /* alpha test ALWAYS */
    GTZ_W(0xd8, 1);             /* colour test ALWAYS */
    GTZ_W(0xd9, 0);
    GTZ_W(0xda, 0);
    GTZ_W(0xdc, 0x00ff0001u);   /* stencil test ALWAYS */
    GTZ_W(0xdd, 0);             /* KEEP, KEEP, KEEP */
    GTZ_W(0xdf, 0x32u);
    GTZ_W(0xe0, 0);
    GTZ_W(0xe1, 0);
    GTZ_W(0xe6, 3);             /* logic op COPY */
    GTZ_W(0xcf, 0);
    GTZ_W(0xcd, 0);
    GTZ_W(0xce, 0);
    GTZ_W(0x53, 0);             /* MATERIALUPDATE: vertex colour is the only colour source */
    GTZ_W(0x55, 0xffffffu);
    GTZ_W(0x58, 0xffu);
    GTZ_W(0x12, 0x0080019cu);   /* through, 8888 colour, float position */
    GTZ_W(0x01, vtx);
    GTZ_W(0x04, (6u << 16) | 2u);   /* sprite */
    GTZ_W(0x0f, 0);
    GTZ_W(0x0c, 0);
#undef GTZ_W
    return n;
}

/* One cell: prepare the blocks, build the list, queue it, wait (bounded), read the blocks back,
   then the `-draw` and `-z` records. */
static void gtz_draw(const struct gtz_cell *c)
{
    static char row[64];
    hle_step(c->name);
    gtz_prepare();
    gtz_vertices(c->zbits);
    const uint32_t words = gtz_list(gtz_phys(s_gtz_vtx), s_gtz_list);
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_gtz_ctx;
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gtz_list, NULL, -1, &args);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GTZ_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GTZ_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GTZ_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GTZ_WAIT_POLL_US);
        }
    }
    volatile uint16_t *fb = (volatile uint16_t *)gtz_mirror(GTZ_FB_OFFSET);
    volatile uint16_t *zb = (volatile uint16_t *)gtz_mirror(GTZ_ZB_OFFSET);
    uint32_t colour_written = 0u;
    uint32_t z_changed = 0u;
    uint32_t z_min = 0xffffffffu;
    uint32_t z_max = 0u;
    uint32_t z_first = 0xffffffffu;
    for (uint32_t i = 0; i < GTZ_PIXELS; i++) {
        colour_written += fb[i] != 0u;
        const uint32_t z = zb[GTZ_ZWORD(i)];
        if (z != GTZ_ZCLEAR) {
            if (z_changed == 0u) {
                z_first = i;
            }
            z_changed++;
            z_min = z < z_min ? z : z_min;
            z_max = z > z_max ? z : z_max;
        }
    }
    for (uint32_t i = 0; i < GTZ_SIDE; i++) {
        s_gtz_row[i] = zb[GTZ_ZWORD((GTZ_Y0 + GTZ_SIDE / 2u) * GTZ_STRIDE + GTZ_X0 + i)];
    }
    const uint32_t draw[16] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                               elapsed, (uint32_t)idle, (uint32_t)reset_rc, words, c->zbits,
                               colour_written, fb[GTZ_CENTRE], z_changed, z_min, z_max, z_first,
                               zb[GTZ_ZWORD(GTZ_Y0 * GTZ_STRIDE + GTZ_X0)],
                               zb[GTZ_ZWORD(GTZ_CENTRE)]};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 16);
    snprintf(row, sizeof(row), "%s-z", c->name);
    hle_record(row, "PASS", 0, s_gtz_row, GTZ_SIDE);
}

/* A refused launch (gs_scanout_refusal): every cell's records and `vram-restore` as SKIP, with
   their usual word counts (all 0) and `refusal` as the result. */
static void gtz_refuse(uint32_t refusal)
{
    static char row[64];
    static const uint32_t zero[16];
    for (uint32_t i = 0; i < GTZ_CELL_COUNT; i++) {
        snprintf(row, sizeof(row), "%s-draw", gtz_cells[i].name);
        hle_record(row, "SKIP", refusal, zero, 16);
        snprintf(row, sizeof(row), "%s-z", gtz_cells[i].name);
        hle_record(row, "SKIP", refusal, zero, GTZ_SIDE);
    }
    hle_record("vram-restore", "SKIP", refusal, zero, 2);
}

static int hle_run(void)
{
    const uint32_t refusal = gs_scanout_refusal();
    if (refusal != 0u) {
        gtz_refuse(refusal);
        return 1;
    }
    volatile uint32_t *vram = (volatile uint32_t *)gtz_mirror(GTZ_SAVE_OFFSET);
    hle_step("vram-save");
    for (uint32_t i = 0; i < GTZ_SAVE_WORDS; i++) {
        s_gtz_save[i] = vram[i];
    }
    for (uint32_t i = 0; i < GTZ_CELL_COUNT; i++) {
        gtz_draw(&gtz_cells[i]);
    }
    hle_step("vram-restore");
    for (uint32_t i = 0; i < GTZ_SAVE_WORDS; i++) {
        vram[i] = s_gtz_save[i];
    }
    __asm__ volatile("sync" ::: "memory");
    uint32_t mismatches = 0u;
    for (uint32_t i = 0; i < GTZ_SAVE_WORDS; i++) {
        mismatches += vram[i] != s_gtz_save[i];
    }
    const uint32_t restore[2] = {GTZ_SAVE_WORDS, mismatches};
    hle_record("vram-restore", mismatches == 0u ? "PASS" : "FAIL", 0, restore, 2);
    return 1;
}

#endif /* GE_CASE_THROUGH_Z */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_MIP

/* ==== GE mip cells (PSP-GE-MIP-001, #1373) ====
 * This block is carried byte for byte by tests/fixtures/psp_oracle/probe_ge_sample.c (the PSP
 * side, CASE=ge-mip) and tests/native/hle_thread_selftest.c (the software GE side);
 * tools/test_psp_oracle.py pins the copy. Each cell is one display list of project-written
 * command words (no game data). It draws into the 16x4 window x 16..31, y 8..11 of a 64x32
 * 8888 colour buffer at VRAM offset GM_FB_OFFSET whose pixels are 0 before the list runs,
 * sampling a 64x64 8888 texture of eight levels in which every level is one colour,
 * gm_level_colour(level), with REPLACE/RGBA and clamped coordinates. A pixel's colour then
 * names the level the GE sampled, or for a filter that blends two levels, the pair and the
 * weight (red is 32 x level, green alternates 255 and 0), whatever texel the coordinates
 * reach. The cells vary only the level-of-detail inputs:
 *   GM_K_SPRITE  a through-mode sprite over the window with texture coordinates (0, 0) to
 *                (u, v) texels: a footprint of u/16 by v/4 texels per pixel;
 *   GM_K_QUAD    a transform-mode triangle strip over the window whose clip w is w0 at the
 *                window's left edge and w1 at its right, with texture coordinates (0, 0) to
 *                (u, v) texels. The vertex z is the clip w (projection column 2 is
 *                (0, 0, 0, 1), column 3 is 0) and clip z is 0.
 * The result is the window's 64 pixels. */

#define GM_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GM_ZB_OFFSET 0x00110000u   /* depth buffer pointer; depth test and writes are off */
#define GM_STRIDE 64u
#define GM_ROWS 32u
#define GM_WX 16u                  /* window x 16..31, y 8..11 */
#define GM_WY 8u
#define GM_WW 16u
#define GM_WH 4u
#define GM_N 64u                   /* pixels in the window */
#define GM_LEVELS 8u
#define GM_TEX_BYTES 22528u        /* room for every level, each at a 64-byte boundary */
#define GM_LIST_WORDS 192u
#define GM_VTX_WORDS 32u

enum { GM_K_SPRITE, GM_K_QUAD };

/* level_mode: TEXLEVEL bits 0-1 (0 automatic, 1 constant, 2 slope); bias: its signed 4.4
   level bias; max_level: TEXMODE's highest level; filter: TEXFILTER (minification |
   magnification << 8); slope: TEXLODSLOPE; u, v: the texel span; w0, w1: GM_K_QUAD's
   clip w at the left and right edges. */
struct gm_cell {
    const char *name;
    uint8_t kind, level_mode, max_level;
    int8_t bias;
    uint16_t filter;
    float slope, u, v, w0, w1;
};

#define GM_CELL_COUNT 66u
static const struct gm_cell gm_cells[GM_CELL_COUNT] = {
    {"c-b0", GM_K_SPRITE, 1u, 7u, 0x00, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b1", GM_K_SPRITE, 1u, 7u, 0x10, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b3", GM_K_SPRITE, 1u, 7u, 0x30, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b7", GM_K_SPRITE, 1u, 7u, 0x70, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b7f", GM_K_SPRITE, 1u, 7u, 0x7f, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-bm1", GM_K_SPRITE, 1u, 7u, -16, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b0f7", GM_K_SPRITE, 1u, 7u, 0x07, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b0f8", GM_K_SPRITE, 1u, 7u, 0x08, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b0f9", GM_K_SPRITE, 1u, 7u, 0x09, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-b1f8", GM_K_SPRITE, 1u, 7u, 0x18, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-b0f1", GM_K_SPRITE, 1u, 7u, 0x01, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-b0f4", GM_K_SPRITE, 1u, 7u, 0x04, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-b0f8", GM_K_SPRITE, 1u, 7u, 0x08, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-b1fc", GM_K_SPRITE, 1u, 7u, 0x1c, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-b6ff", GM_K_SPRITE, 1u, 7u, 0x6f, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-b7f8", GM_K_SPRITE, 1u, 7u, 0x78, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-max2-b4", GM_K_SPRITE, 1u, 2u, 0x40, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"cl-max2-b2f8", GM_K_SPRITE, 1u, 2u, 0x28, 0x006u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-nomip-b3", GM_K_SPRITE, 1u, 7u, 0x30, 0x000u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-f5-b2", GM_K_SPRITE, 1u, 7u, 0x20, 0x005u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"c-f7-b2f8", GM_K_SPRITE, 1u, 7u, 0x28, 0x007u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"m3-b2", GM_K_SPRITE, 3u, 7u, 0x20, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"m3-b0-4x", GM_K_SPRITE, 3u, 7u, 0x00, 0x004u, 0.0f, 64.0f, 16.0f, 0.0f, 0.0f},
    {"a-1x", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    {"a-2x", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 32.0f, 8.0f, 0.0f, 0.0f},
    {"a-4x", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 64.0f, 16.0f, 0.0f, 0.0f},
    {"a-8x", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 128.0f, 32.0f, 0.0f, 0.0f},
    {"a-16x", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 256.0f, 64.0f, 0.0f, 0.0f},
    {"a-1x5", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 24.0f, 6.0f, 0.0f, 0.0f},
    {"a-3x", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 48.0f, 12.0f, 0.0f, 0.0f},
    {"a-half", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 8.0f, 2.0f, 0.0f, 0.0f},
    {"al-1x5", GM_K_SPRITE, 0u, 7u, 0x00, 0x006u, 0.0f, 24.0f, 6.0f, 0.0f, 0.0f},
    {"al-3x", GM_K_SPRITE, 0u, 7u, 0x00, 0x006u, 0.0f, 48.0f, 12.0f, 0.0f, 0.0f},
    {"al-6x", GM_K_SPRITE, 0u, 7u, 0x00, 0x006u, 0.0f, 96.0f, 24.0f, 0.0f, 0.0f},
    {"a-u4", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 64.0f, 4.0f, 0.0f, 0.0f},
    {"a-v4", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 16.0f, 16.0f, 0.0f, 0.0f},
    {"a-u4v2", GM_K_SPRITE, 0u, 7u, 0x00, 0x004u, 0.0f, 64.0f, 8.0f, 0.0f, 0.0f},
    {"al-u3v2", GM_K_SPRITE, 0u, 7u, 0x00, 0x006u, 0.0f, 48.0f, 8.0f, 0.0f, 0.0f},
    {"a-4x-b1", GM_K_SPRITE, 0u, 7u, 0x10, 0x004u, 0.0f, 64.0f, 16.0f, 0.0f, 0.0f},
    {"a-4x-bm1", GM_K_SPRITE, 0u, 7u, -16, 0x004u, 0.0f, 64.0f, 16.0f, 0.0f, 0.0f},
    {"al-2x-b0f8", GM_K_SPRITE, 0u, 7u, 0x08, 0x006u, 0.0f, 32.0f, 8.0f, 0.0f, 0.0f},
    {"a-quad-w2", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 32.0f, 8.0f, 2.0f, 2.0f},
    {"a-quad-w1to4", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 32.0f, 8.0f, 1.0f, 4.0f},
    {"s-s1-w1", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 1.0f, 1.0f},
    {"s-s1-w2", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 2.0f, 2.0f},
    {"s-s1-w3", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 3.0f, 3.0f},
    {"s-s1-w4", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 4.0f, 4.0f},
    {"s-s1-w8", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 8.0f, 8.0f},
    {"s-s1-wh", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 0.5f, 0.5f},
    {"s-s2-w1", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 2.0f, 16.0f, 4.0f, 1.0f, 1.0f},
    {"s-s2-w4", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 2.0f, 16.0f, 4.0f, 4.0f, 4.0f},
    {"s-sh-w8", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 0.5f, 16.0f, 4.0f, 8.0f, 8.0f},
    {"s-s1-w2-b1", GM_K_QUAD, 2u, 7u, 0x10, 0x006u, 1.0f, 16.0f, 4.0f, 2.0f, 2.0f},
    {"s-s1-w2-4x", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 64.0f, 16.0f, 2.0f, 2.0f},
    {"sn-s1-w3", GM_K_QUAD, 2u, 7u, 0x00, 0x004u, 1.0f, 16.0f, 4.0f, 3.0f, 3.0f},
    {"s-s1-w1to8", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 1.0f, 8.0f},
    {"s-spr-s4", GM_K_SPRITE, 2u, 7u, 0x00, 0x006u, 4.0f, 16.0f, 4.0f, 0.0f, 0.0f},
    /* Varying-w confirmation cells (#1373, 2026-11-03): the span rule's rho term (largest
       gradient component or u-along-x and v-along-y only), mirrored ramps, a non-power-of-two
       footprint, nearest-level rounding, a bias after the two logarithms and the slope mode. */
    {"a-quad-v16-w1to8", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 16.0f, 16.0f, 1.0f, 8.0f},
    {"a-quad-v16-w8to1", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 16.0f, 16.0f, 8.0f, 1.0f},
    {"a-quad-v8-w1to8", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 8.0f, 8.0f, 1.0f, 8.0f},
    {"a-quad-u48-w1to4", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 48.0f, 12.0f, 1.0f, 4.0f},
    {"a-quad-w4to1", GM_K_QUAD, 0u, 7u, 0x00, 0x006u, 0.0f, 32.0f, 8.0f, 4.0f, 1.0f},
    {"an-quad-w1to4", GM_K_QUAD, 0u, 7u, 0x00, 0x004u, 0.0f, 32.0f, 8.0f, 1.0f, 4.0f},
    {"a-quad-w1to4-bm1f8", GM_K_QUAD, 0u, 7u, -24, 0x006u, 0.0f, 32.0f, 8.0f, 1.0f, 4.0f},
    {"s-s1-w8to1", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 1.0f, 16.0f, 4.0f, 8.0f, 1.0f},
    {"s-s3-w1to8", GM_K_QUAD, 2u, 7u, 0x00, 0x006u, 3.0f, 16.0f, 4.0f, 1.0f, 8.0f},
};

/* Level `level`'s side in texels, its buffer width (whole 16-byte rows: at least 4 texels)
   and its byte offset in the texture block. */
static uint32_t gm_level_side(uint32_t level)
{
    const uint32_t side = 64u >> level;
    return side ? side : 1u;
}

static uint32_t gm_level_bufw(uint32_t level)
{
    const uint32_t side = gm_level_side(level);
    return side < 4u ? 4u : side;
}

static uint32_t gm_level_offset(uint32_t level)
{
    uint32_t off = 0;
    for (uint32_t l = 0; l < level; l++) {
        off += (gm_level_bufw(l) * 4u * gm_level_side(l) + 63u) & ~63u;
    }
    return off;
}

/* Every texel of level `level`: red 32 x level, green 255 on even levels and 0 on odd ones,
   blue 0x80, alpha 0xff. */
static uint32_t gm_level_colour(uint32_t level)
{
    return 0xff800000u | ((level & 1u) ? 0u : 0x0000ff00u) | (level * 32u);
}

/* The texture block: every level filled with its colour. Returns the byte count. */
static uint32_t gm_texture(uint8_t *out)
{
    uint32_t end = 0;
    for (uint32_t l = 0; l < GM_LEVELS; l++) {
        const uint32_t base = gm_level_offset(l);
        const uint32_t texels = gm_level_bufw(l) * gm_level_side(l);
        const uint32_t c = gm_level_colour(l);
        for (uint32_t i = 0; i < texels; i++) {
            for (uint32_t b = 0; b < 4u; b++) {
                out[base + 4u * i + b] = (uint8_t)(c >> (8u * b));
            }
        }
        end = base + 4u * texels;
    }
    return end;
}

static uint32_t gm_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* One vertex of type 0x183 (through or not): float u, v; float x, y, z. */
static uint32_t gm_vtx(uint32_t *out, float u, float v, float x, float y, float z)
{
    out[0] = gm_fbits(u);
    out[1] = gm_fbits(v);
    out[2] = gm_fbits(x);
    out[3] = gm_fbits(y);
    out[4] = gm_fbits(z);
    return 5u;
}

/* The cell's vertex words; returns the count. GM_K_QUAD positions are the clip x, y that the
   viewport maps back to window pixels at clip w = z: x = 32 + 32 X / w, y = 16 + 16 Y / w on
   the 64x32 buffer. */
static uint32_t gm_vertices(const struct gm_cell *c, uint32_t *out)
{
    const float x0 = (float)GM_WX, y0 = (float)GM_WY;
    const float x1 = x0 + (float)GM_WW, y1 = y0 + (float)GM_WH;
    uint32_t n = 0;
    if (c->kind == GM_K_SPRITE) {
        n += gm_vtx(out + n, 0.0f, 0.0f, x0, y0, 0.0f);
        n += gm_vtx(out + n, c->u, c->v, x1, y1, 0.0f);
        return n;
    }
    const float su = c->u / 64.0f, sv = c->v / 64.0f;
    const float xl = (x0 - 32.0f) / 32.0f, xr = (x1 - 32.0f) / 32.0f;
    const float yt = (y0 - 16.0f) / 16.0f, yb = (y1 - 16.0f) / 16.0f;
    n += gm_vtx(out + n, 0.0f, 0.0f, xl * c->w0, yt * c->w0, c->w0);
    n += gm_vtx(out + n, su, 0.0f, xr * c->w1, yt * c->w1, c->w1);
    n += gm_vtx(out + n, 0.0f, sv, xl * c->w0, yb * c->w0, c->w0);
    n += gm_vtx(out + n, su, sv, xr * c->w1, yb * c->w1, c->w1);
    return n;
}

/* The cell's display list for vertex words at `vtx` and the texture block at `tex` (physical
   addresses); returns the word count. Every state the draw reads is set. */
static uint32_t gm_list(const struct gm_cell *c, uint32_t vtx, uint32_t tex, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    static const float ident43[12] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    /* Clip x, y as given, clip z 0, clip w the vertex z. */
    static const float proj[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                   0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    const uint32_t full = (GM_STRIDE - 1u) | ((GM_ROWS - 1u) << 10);
    uint32_t n = 0;
#define GM_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GM_W(0x10, (vtx >> 8) & 0x000f0000u);
    GM_W(0x9c, GM_FB_OFFSET);
    GM_W(0x9d, GM_STRIDE);
    GM_W(0xd2, 3u);
    GM_W(0x9e, GM_ZB_OFFSET);
    GM_W(0x9f, GM_STRIDE);
    GM_W(0x15, 0);
    GM_W(0x16, full);
    GM_W(0xd4, 0);
    GM_W(0xd5, full);
    GM_W(0xd6, 0);
    GM_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GM_W(off_units[i], 0);
    }
    GM_W(0x50, 0);              /* flat shading */
    GM_W(0xd3, 0);              /* clear mode off */
    GM_W(0xe7, 1);              /* depth writes off */
    GM_W(0xe8, 0);
    GM_W(0xe9, 0);
    GM_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GM_W(0xd8, 1);              /* colour test ALWAYS */
    GM_W(0xd9, 0);
    GM_W(0xda, 0);
    GM_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GM_W(0xdd, 0);              /* KEEP, KEEP, KEEP */
    GM_W(0xde, 1);              /* depth test ALWAYS */
    GM_W(0xdf, 0x32u);
    GM_W(0xe0, 0);
    GM_W(0xe1, 0);
    GM_W(0xe6, 3);              /* logic op COPY */
    GM_W(0xe2, 0x1d0cu);        /* the PSP SDK default dither matrix */
    GM_W(0xe3, 0xf3e2u);
    GM_W(0xe4, 0x0c1du);
    GM_W(0xe5, 0xe2f3u);
    GM_W(0xcf, 0);
    GM_W(0xcd, 0);
    GM_W(0xce, 0);
    GM_W(0x55, 0xffffffu);
    GM_W(0x58, 0xffu);
    GM_W(0x1e, 1);              /* texture on */
    GM_W(0xc0, 0);              /* UV mapping */
    GM_W(0xc2, (uint32_t)c->max_level << 16);
    GM_W(0xc3, 3);              /* 8888 */
    for (uint32_t l = 0; l < GM_LEVELS; l++) {
        const uint32_t a = tex + gm_level_offset(l);
        uint32_t log2 = 0;
        while ((1u << log2) < gm_level_side(l)) {
            log2++;
        }
        GM_W(0xa0 + l, a);
        GM_W(0xa8 + l, ((a >> 8) & 0x000f0000u) | gm_level_bufw(l));
        GM_W(0xb8 + l, (log2 << 8) | log2);
    }
    GM_W(0xc6, c->filter);
    GM_W(0xc7, 0x101u);         /* clamp u and v */
    GM_W(0xc8, ((uint32_t)(uint8_t)c->bias << 16) | c->level_mode);
    GM_W(0xd0, gm_fbits(c->slope) >> 8);
    GM_W(0xc9, 0x103u);         /* REPLACE, RGBA */
    GM_W(0xca, 0);
    GM_W(0x48, gm_fbits(1.0f) >> 8);
    GM_W(0x49, gm_fbits(1.0f) >> 8);
    GM_W(0x4a, 0);
    GM_W(0x4b, 0);
    GM_W(0xcb, 0);              /* texture flush */
    if (c->kind == GM_K_SPRITE) {
        GM_W(0x4c, 0);
        GM_W(0x4d, 0);
        GM_W(0x12, 0x00800183u);  /* through, float uv, float position */
        GM_W(0x01, vtx);
        GM_W(0x04, (6u << 16) | 2u);
    } else {
        GM_W(0x3a, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            GM_W(0x3b, gm_fbits(ident43[i]) >> 8);
        }
        GM_W(0x3c, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            GM_W(0x3d, gm_fbits(ident43[i]) >> 8);
        }
        GM_W(0x3e, 0);
        for (uint32_t i = 0; i < 16u; i++) {
            GM_W(0x3f, gm_fbits(proj[i]) >> 8);
        }
        GM_W(0x42, gm_fbits(32.0f) >> 8);   /* viewport: x = 32 + 32 X, y = 16 + 16 Y */
        GM_W(0x43, gm_fbits(16.0f) >> 8);
        GM_W(0x44, 0);
        GM_W(0x45, gm_fbits(2048.0f) >> 8);
        GM_W(0x46, gm_fbits(2048.0f) >> 8);
        GM_W(0x47, gm_fbits(32768.0f) >> 8);
        GM_W(0x4c, (2048u - 32u) << 4);
        GM_W(0x4d, (2048u - 16u) << 4);
        GM_W(0x12, 0x00000183u);  /* transform, float uv, float position */
        GM_W(0x01, vtx);
        GM_W(0x04, (4u << 16) | 4u);
    }
    GM_W(0x0f, 0);
    GM_W(0x0c, 0);
#undef GM_W
    return n;
}

/* FNV-1a 64 over the window's 64 result words, each little-endian. */
static uint64_t gm_digest(const uint32_t *px)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GM_N; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            h ^= (px[i] >> (8u * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}
/* ==== end of the GE mip cells ==== */

#define GM_WAIT_POLLS 5000u         /* 5000 x 100 us: a half-second bound per draw */
#define GM_WAIT_POLL_US 100u

static uint8_t s_gm_tex[GM_TEX_BYTES] __attribute__((aligned(64)));
static uint32_t s_gm_list[GM_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gm_vtx[GM_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_gm_win[GM_N];

static uint32_t gm_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the 8 KiB colour block at VRAM offset GM_FB_OFFSET. */
static volatile uint32_t *gm_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GM_FB_OFFSET);
}

/* One cell: clear the block, queue the list, wait (bounded), read the window back, then the
   records: `<cell>-draw` (the GE wait outcome and the window digest) and one `<cell>-rN`
   record per window row. */
static void gm_draw(const struct gm_cell *c, uint32_t tex)
{
    static char row[64];
    hle_step(c->name);
    volatile uint32_t *fb = gm_fb();
    for (unsigned i = 0; i < GM_STRIDE * GM_ROWS; i++) {
        fb[i] = 0u;
    }
    __asm__ volatile("sync" ::: "memory");
    (void)gm_vertices(c, s_gm_vtx);
    const uint32_t words = gm_list(c, gm_phys(s_gm_vtx), tex, s_gm_list);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gm_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GM_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GM_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GM_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GM_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GM_N; i++) {
        s_gm_win[i] = fb[(GM_WY + i / GM_WW) * GM_STRIDE + GM_WX + i % GM_WW];
    }
    const uint64_t digest = gm_digest(s_gm_win);
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, (uint32_t)idle, (uint32_t)reset_rc, words,
                              (uint32_t)digest, (uint32_t)(digest >> 32)};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 9);
    for (uint32_t y = 0; y < GM_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", c->name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_gm_win[y * GM_WW], GM_WW);
    }
}

static int hle_run(void)
{
    (void)gm_texture(s_gm_tex);
    for (uint32_t i = 0; i < GM_CELL_COUNT; i++) {
        gm_draw(&gm_cells[i], gm_phys(s_gm_tex));
    }
    return 1;
}

#endif /* GE_CASE_MIP */

/* ------------------------------------------------------------------------- */

#if PSP_ORACLE_CASE == GE_CASE_LIGHT

#include <math.h>

/* GE lighting cells (PSP-GE-LIGHT-001, #1732). Each draw is one display list of project-written
 * command words (no game data): transform mode, world = view = identity, an orthographic
 * projection (clip = vertex position, w = 1) and the ge-mip viewport (screen x = 32 + 32 X,
 * y = 16 + 16 Y on a 64x32 8888 buffer). Sample i is a flat-shaded quad (two triangles, six
 * vertices of type float normal | float position, all with the same normal) covering
 * [x - 0.375, x + 0.625] x [y - 0.375, y + 0.625] for the pixel (x, y) = (16 + i % 16,
 * 8 + i / 16): its pixel whether the GE samples at the integer or the half-integer point, and
 * no neighbour. Every per-fragment unit, texturing, fog, dither, blending and culling is off,
 * so the pixel is the lit vertex colour.
 *
 * One light, light 0, directional (type 0) with position (0, 0, 1): the Blinn half vector with
 * the eye (0, 0, 1) is (0, 0, 2), so N.L and N.H are both the normal's z. MATERIALUPDATE 0,
 * emissive, material ambient, scene ambient and the light's ambient colour 0; material and
 * scene ambient alpha 0xff, light mode single colour.
 *   family s (specular):        light component 1, light diffuse 0, light specular and
 *                               material specular 0xffffff, material diffuse 0;
 *   family d (powered diffuse): light component 2, light diffuse and material diffuse
 *                               0xffffff, light and material specular 0.
 * The specular coefficient k is the float's top 24 bits (exact for every k here).
 *
 * Normals: (0, y, z) in float. Samples 0..255 have z = powf((j + 0.5) / 256, 1 / k), so z^k
 * spreads over 0..1; samples 256..271 have z = 1 - m 2^-24 for m = 0..15. y is
 * sqrtf(max(0, 1 - z z)). Both are computed on the PSP CPU and recorded bit for bit, so the
 * host needs no libm of its own to know the GE's input. */

#define GL_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GL_ZB_OFFSET 0x00110000u   /* depth buffer pointer; depth test and writes are off */
#define GL_STRIDE 64u
#define GL_ROWS 32u
#define GL_WX 16u                  /* window x 16..31, y 8..24 */
#define GL_WY 8u
#define GL_WW 16u
#define GL_WH 17u
#define GL_N 272u                  /* samples: one per window pixel */
#define GL_SPREAD 256u             /* samples 0..255 spread z^k over 0..1; 256..271 near 1 */
#define GL_VTX_FLOATS 6u           /* nx, ny, nz, x, y, z */
#define GL_VTX_PER_SAMPLE 6u
#define GL_VTX_WORDS (GL_N * GL_VTX_PER_SAMPLE * GL_VTX_FLOATS)
#define GL_LIST_WORDS 160u
#define GL_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per draw */
#define GL_WAIT_POLL_US 100u

struct gl_coef {
    const char *name;
    float k;
};

#define GL_COEF_COUNT 10u
static const struct gl_coef gl_coefs[GL_COEF_COUNT] = {
    {"k1", 1.0f}, {"k2", 2.0f}, {"k3p5", 3.5f}, {"k8", 8.0f}, {"k10", 10.0f},
    {"k16", 16.0f}, {"k31", 31.0f}, {"k64", 64.0f}, {"k100", 100.0f}, {"k128", 128.0f},
};

/* Family s: light component 1, specular colours white. Family d: component 2, diffuse white. */
struct gl_family {
    const char *name;
    uint32_t comp, light_diffuse, light_specular, mat_diffuse, mat_specular;
};

static const struct gl_family gl_families[2] = {
    {"s", 1u, 0x000000u, 0xffffffu, 0x000000u, 0xffffffu},
    {"d", 2u, 0xffffffu, 0x000000u, 0xffffffu, 0x000000u},
};

static float s_gl_vtx[GL_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_gl_list[GL_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gl_ny[GL_N];
static uint32_t s_gl_nz[GL_N];
static uint32_t s_gl_win[GL_N];

static uint32_t gl_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static float gl_bitsf(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static uint32_t gl_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the 8 KiB colour block at VRAM offset GL_FB_OFFSET. */
static volatile uint32_t *gl_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GL_FB_OFFSET);
}

/* The 272 normals for coefficient k, as float bits. */
static void gl_normals(float k)
{
    const float inv = 1.0f / k;
    for (uint32_t i = 0; i < GL_N; i++) {
        float z;
        if (i < GL_SPREAD) {
            z = powf(((float)i + 0.5f) / (float)GL_SPREAD, inv);
            if (!(z <= 1.0f)) {
                z = 1.0f;
            }
            if (z < 0.0f) {
                z = 0.0f;
            }
        } else {
            z = 1.0f - (float)(i - GL_SPREAD) * 0x1p-24f;
        }
        const float y = sqrtf(fmaxf(0.0f, 1.0f - z * z));
        s_gl_nz[i] = gl_fbits(z);
        s_gl_ny[i] = gl_fbits(y);
    }
}

/* Every sample's six vertices: float normal (0, y, z), then float position (X, Y, 0) in clip
   units of the viewport, x = 32 + 32 X and y = 16 + 16 Y. Every coordinate is a multiple of
   1/8 pixel, so the clip values and their screen positions are exact. */
static void gl_vertices(void)
{
    static const float corner[GL_VTX_PER_SAMPLE][2] = {
        {-0.375f, -0.375f}, {0.625f, -0.375f}, {-0.375f, 0.625f},
        {-0.375f, 0.625f}, {0.625f, -0.375f}, {0.625f, 0.625f},
    };
    float *v = s_gl_vtx;
    for (uint32_t i = 0; i < GL_N; i++) {
        const float px = (float)(GL_WX + i % GL_WW);
        const float py = (float)(GL_WY + i / GL_WW);
        const float ny = gl_bitsf(s_gl_ny[i]);
        const float nz = gl_bitsf(s_gl_nz[i]);
        for (uint32_t c = 0; c < GL_VTX_PER_SAMPLE; c++) {
            *v++ = 0.0f;
            *v++ = ny;
            *v++ = nz;
            *v++ = (px + corner[c][0] - 32.0f) / 32.0f;
            *v++ = (py + corner[c][1] - 16.0f) / 16.0f;
            *v++ = 0.0f;
        }
    }
}

/* The draw's display list for vertex words at `vtx` (physical address); returns the word count.
   Every state the draw reads is set. */
static uint32_t gl_list(const struct gl_family *f, float k, uint32_t vtx, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    static const float ident43[12] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    static const float proj[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                   0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const uint32_t full = (GL_STRIDE - 1u) | ((GL_ROWS - 1u) << 10);
    const uint32_t one = gl_fbits(1.0f) >> 8;
    uint32_t n = 0;
#define GL_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GL_W(0x10, (vtx >> 8) & 0x000f0000u);
    GL_W(0x9c, GL_FB_OFFSET);
    GL_W(0x9d, GL_STRIDE);
    GL_W(0xd2, 3u);             /* 8888 */
    GL_W(0x9e, GL_ZB_OFFSET);
    GL_W(0x9f, GL_STRIDE);
    GL_W(0x15, 0);
    GL_W(0x16, full);
    GL_W(0xd4, 0);
    GL_W(0xd5, full);
    GL_W(0xd6, 0);
    GL_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GL_W(off_units[i], 0);
    }
    GL_W(0x1e, 0);              /* texture off */
    GL_W(0xc9, 0);              /* texture function MODULATE, RGB, no colour doubling */
    GL_W(0x50, 0);              /* flat shading */
    GL_W(0xd3, 0);              /* clear mode off */
    GL_W(0xe7, 1);              /* depth writes off */
    GL_W(0xe8, 0);
    GL_W(0xe9, 0);
    GL_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GL_W(0xd8, 1);              /* colour test ALWAYS */
    GL_W(0xd9, 0);
    GL_W(0xda, 0);
    GL_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GL_W(0xdd, 0);              /* KEEP, KEEP, KEEP */
    GL_W(0xde, 1);              /* depth test ALWAYS */
    GL_W(0xdf, 0x32u);
    GL_W(0xe0, 0);
    GL_W(0xe1, 0);
    GL_W(0xe6, 3);              /* logic op COPY */
    GL_W(0xcf, 0);
    GL_W(0xcd, 0);
    GL_W(0xce, 0);
    /* Material and scene. */
    GL_W(0x51, 0);              /* normals not reversed */
    GL_W(0x53, 0);              /* MATERIALUPDATE: every material colour from its register */
    GL_W(0x54, 0);              /* emissive */
    GL_W(0x55, 0);              /* material ambient */
    GL_W(0x56, f->mat_diffuse);
    GL_W(0x57, f->mat_specular);
    GL_W(0x58, 0xffu);          /* material alpha */
    GL_W(0x5b, gl_fbits(k) >> 8);
    GL_W(0x5c, 0);              /* scene ambient colour */
    GL_W(0x5d, 0xffu);          /* scene ambient alpha */
    GL_W(0x5e, 0);              /* light mode: single colour */
    /* Light 0: directional, position (0, 0, 1); lights 1-3 off. */
    GL_W(0x5f, f->comp);
    for (uint32_t i = 1; i < 4u; i++) {
        GL_W(0x5f + i, 0);
    }
    GL_W(0x63, 0);
    GL_W(0x64, 0);
    GL_W(0x65, one);
    GL_W(0x6f, 0);              /* direction, used only by spot lights */
    GL_W(0x70, 0);
    GL_W(0x71, one);
    GL_W(0x7b, one);            /* attenuation 1, 0, 0, used only by point and spot lights */
    GL_W(0x7c, 0);
    GL_W(0x7d, 0);
    GL_W(0x8f, 0);              /* light 0 ambient */
    GL_W(0x90, f->light_diffuse);
    GL_W(0x91, f->light_specular);
    GL_W(0x18, 1);
    GL_W(0x19, 0);
    GL_W(0x1a, 0);
    GL_W(0x1b, 0);
    GL_W(0x17, 1);              /* lighting on */
    /* Transform. */
    GL_W(0x3a, 0);
    for (uint32_t i = 0; i < 12u; i++) {
        GL_W(0x3b, gl_fbits(ident43[i]) >> 8);
    }
    GL_W(0x3c, 0);
    for (uint32_t i = 0; i < 12u; i++) {
        GL_W(0x3d, gl_fbits(ident43[i]) >> 8);
    }
    GL_W(0x3e, 0);
    for (uint32_t i = 0; i < 16u; i++) {
        GL_W(0x3f, gl_fbits(proj[i]) >> 8);
    }
    GL_W(0x42, gl_fbits(32.0f) >> 8);   /* viewport: x = 32 + 32 X, y = 16 + 16 Y */
    GL_W(0x43, gl_fbits(16.0f) >> 8);
    GL_W(0x44, 0);
    GL_W(0x45, gl_fbits(2048.0f) >> 8);
    GL_W(0x46, gl_fbits(2048.0f) >> 8);
    GL_W(0x47, gl_fbits(32768.0f) >> 8);
    GL_W(0x4c, (2048u - 32u) << 4);
    GL_W(0x4d, (2048u - 16u) << 4);
    GL_W(0x12, 0x000001e0u);    /* transform, float normal, float position */
    GL_W(0x01, vtx);
    GL_W(0x04, (3u << 16) | (GL_N * GL_VTX_PER_SAMPLE));   /* triangles */
    GL_W(0x0f, 0);
    GL_W(0x0c, 0);
#undef GL_W
    return n;
}

/* One draw: clear the block, queue the list, wait (bounded), read the window back, then the
   records: `<f>-<k>-draw` (the GE wait outcome, the list length, k and the light component) and
   one `<f>-<k>-rN` record per window row. */
static void gl_draw(const struct gl_family *f, const struct gl_coef *c)
{
    static char name[32];
    static char row[48];
    snprintf(name, sizeof(name), "%s-%s", f->name, c->name);
    hle_step(name);
    volatile uint32_t *fb = gl_fb();
    for (unsigned i = 0; i < GL_STRIDE * GL_ROWS; i++) {
        fb[i] = 0u;
    }
    __asm__ volatile("sync" ::: "memory");
    const uint32_t words = gl_list(f, c->k, gl_phys(s_gl_vtx), s_gl_list);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gl_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GL_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GL_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GL_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GL_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GL_N; i++) {
        s_gl_win[i] = fb[(GL_WY + i / GL_WW) * GL_STRIDE + GL_WX + i % GL_WW];
    }
    const uint32_t draw[10] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                               elapsed, (uint32_t)idle, (uint32_t)reset_rc, words,
                               gl_fbits(c->k), gl_fbits(c->k) >> 8, f->comp};
    snprintf(row, sizeof(row), "%s-draw", name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 10);
    for (uint32_t y = 0; y < GL_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_gl_win[y * GL_WW], GL_WW);
    }
}

/* Per coefficient: the normals' z rows, their y rows, then the s and d draws. */
static int hle_run(void)
{
    static char row[48];
    for (uint32_t ci = 0; ci < GL_COEF_COUNT; ci++) {
        const struct gl_coef *c = &gl_coefs[ci];
        gl_normals(c->k);
        gl_vertices();
        for (uint32_t y = 0; y < GL_WH; y++) {
            snprintf(row, sizeof(row), "%s-z%u", c->name, (unsigned int)y);
            hle_record(row, "PASS", gl_fbits(c->k), &s_gl_nz[y * GL_WW], GL_WW);
        }
        for (uint32_t y = 0; y < GL_WH; y++) {
            snprintf(row, sizeof(row), "%s-y%u", c->name, (unsigned int)y);
            hle_record(row, "PASS", gl_fbits(c->k), &s_gl_ny[y * GL_WW], GL_WW);
        }
        for (uint32_t fi = 0; fi < 2u; fi++) {
            gl_draw(&gl_families[fi], c);
        }
    }
    return 1;
}

#endif /* GE_CASE_LIGHT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_OVERLAP

/* ==== GE overlap cells (PSP-GE-OVERLAP-001, #2109) ====
 * Whether a primitive that blends reads the colour an earlier primitive of the same PRIM
 * command wrote, and what the GE stores when it does, in 8888 and in 5650 with and without
 * dithering. Each cell is one display list of project-written command words (no game data)
 * that draws through-mode, untextured, flat-coloured layers into the 16x4 window x 16..31,
 * y 8..11 of a 64x32 colour buffer at VRAM offset GO_FB_OFFSET whose other pixels are 0 and
 * whose window holds go_dst() before the list runs. Every per-fragment unit is off except
 * blending (source alpha, one minus source alpha, add) and, on the `565d` cells, dithering
 * with the PSP SDK's default matrix. Depth test and writes are off.
 *
 * Layers, in window x (every layer covers the window's four rows; x1 is exclusive):
 *   A: x 0..10, ABGR 0xa0f808f8;   B: x 6..16, ABGR 0x601010f0;   C: x 3..13, ABGR 0x8080f010.
 * A shape lists its layers in draw order. `-1p` draws them all with one PRIM command and
 * `-np` with one PRIM per layer (the control: separate primitives, as a batch boundary
 * would). `t` shapes draw each layer as a two-triangle quad instead of a sprite. The
 * destination's red and blue are below 0x80 and its green at or above it; A and B have high
 * red and low green, so both are far from it, and they differ in blue. Wherever two layers
 * overlap, the in-order result, the result of every layer reading the pre-PRIM destination,
 * and (for A and B) the result in the other order differ by at least three 5650 steps in some
 * channel (tools/test_psp_oracle.py checks this), so the cells cannot pass by rounding alone.
 * The result is the window's 64 pixels (5650 zero-extended). */

#define GO_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GO_ZB_OFFSET 0x00110000u   /* depth buffer pointer; depth test and writes are off */
#define GO_STRIDE 64u
#define GO_ROWS 32u
#define GO_WX 16u                  /* window x 16..31, y 8..11 */
#define GO_WY 8u
#define GO_WW 16u
#define GO_WH 4u
#define GO_N 64u                   /* pixels in the window */
#define GO_LIST_WORDS 192u
#define GO_VTX_WORDS 96u           /* three triangle-pair layers: 18 vertices of 4 words */
#define GO_Z 32768.0f

/* x0, x1 (window x, x1 exclusive) and the ABGR colour of layers A, B and C. */
struct go_layer {
    uint8_t x0, x1;
    uint32_t col;
};
static const struct go_layer go_layers[3] = {
    {0u, 10u, 0xa0f808f8u},
    {6u, 16u, 0x601010f0u},
    {3u, 13u, 0x8080f010u},
};

/* layers: draw order, as letters A to C; split: one PRIM per layer instead of one PRIM;
   tri: two-triangle quads instead of sprites. */
struct go_shape {
    const char *name;
    const char *layers;
    uint8_t split, tri;
};
#define GO_SHAPE_COUNT 10u
static const struct go_shape go_shapes[GO_SHAPE_COUNT] = {
    {"a", "A", 0u, 0u},
    {"b", "B", 0u, 0u},
    {"ab-1p", "AB", 0u, 0u},
    {"ab-np", "AB", 1u, 0u},
    {"ba-1p", "BA", 0u, 0u},
    {"aa-1p", "AA", 0u, 0u},
    {"abc-1p", "ABC", 0u, 0u},
    {"abc-np", "ABC", 1u, 0u},
    {"tab-1p", "AB", 0u, 1u},
    {"tab-np", "AB", 1u, 1u},
};

/* psm: framebuffer format; dither: dithering on. */
struct go_format {
    const char *name;
    uint8_t psm, dither;
};
#define GO_FORMAT_COUNT 3u
static const struct go_format go_formats[GO_FORMAT_COUNT] = {
    {"8888", 3u, 0u},
    {"565d", 0u, 1u},
    {"565", 0u, 0u},
};

/* A fixed integer hash of the window index. */
static uint32_t go_hash(uint32_t i)
{
    uint32_t x = i * 0x9e3779b9u + 0x7f4a7c15u;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    x *= 0x297a2d39u;
    x ^= x >> 15;
    return x;
}

/* Window pixel i before the draw: red and blue 0x00..0x7f, green 0x80..0xff, any alpha; in
   5650 the top bits of each channel (red in bits 0-4, green 5-10, blue 11-15). */
static uint32_t go_dst(uint32_t psm, uint32_t i)
{
    const uint32_t h = go_hash(i);
    const uint32_t r = h & 0x7fu;
    const uint32_t g = 0x80u | ((h >> 8) & 0x7fu);
    const uint32_t b = (h >> 16) & 0x7fu;
    if (psm == 3u) {
        return r | (g << 8) | (b << 16) | (h & 0xff000000u);
    }
    return (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
}

static uint32_t go_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* One through-mode vertex: 8888 colour; float x, y, z (vertex type 0x80019c). */
static uint32_t go_vtx(uint32_t *out, uint32_t col, float x, float y)
{
    out[0] = col;
    out[1] = go_fbits(x);
    out[2] = go_fbits(y);
    out[3] = go_fbits(GO_Z);
    return 4u;
}

/* Layer l's vertices in screen pixels: a sprite (two corners) or two triangles that share the
   diagonal; returns the word count. */
static uint32_t go_layer_vertices(const struct go_layer *l, uint8_t tri, uint32_t *out)
{
    const float x0 = (float)(GO_WX + l->x0);
    const float x1 = (float)(GO_WX + l->x1);
    const float y0 = (float)GO_WY;
    const float y1 = (float)(GO_WY + GO_WH);
    uint32_t n = 0;
    if (!tri) {
        n += go_vtx(out + n, l->col, x0, y0);
        n += go_vtx(out + n, l->col, x1, y1);
        return n;
    }
    n += go_vtx(out + n, l->col, x0, y0);
    n += go_vtx(out + n, l->col, x1, y0);
    n += go_vtx(out + n, l->col, x0, y1);
    n += go_vtx(out + n, l->col, x1, y0);
    n += go_vtx(out + n, l->col, x1, y1);
    n += go_vtx(out + n, l->col, x0, y1);
    return n;
}

/* The shape's vertex words, layer after layer; returns the count. */
static uint32_t go_vertices(const struct go_shape *s, uint32_t *out)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < 3u && s->layers[i] != '\0'; i++) {
        n += go_layer_vertices(&go_layers[s->layers[i] - 'A'], s->tri, out + n);
    }
    return n;
}

/* The cell's display list for vertex words at `vtx` (physical address); returns the word
   count. Every state the draw reads is set. */
static uint32_t go_list(const struct go_shape *s, const struct go_format *f, uint32_t vtx,
                        uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1eu, 0x1fu, 0x20u,
                                          0x21u, 0x22u, 0x23u, 0x24u, 0x25u, 0x27u};
    const uint32_t full = (GO_STRIDE - 1u) | ((GO_ROWS - 1u) << 10);
    const uint32_t per_layer = s->tri ? 6u : 2u;
    const uint32_t prim = s->tri ? 3u : 6u;
    const uint32_t layers = (uint32_t)strlen(s->layers);
    uint32_t n = 0;
#define GO_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GO_W(0x10, (vtx >> 8) & 0x000f0000u);
    GO_W(0x9c, GO_FB_OFFSET);
    GO_W(0x9d, GO_STRIDE);
    GO_W(0xd2, f->psm);
    GO_W(0x9e, GO_ZB_OFFSET);
    GO_W(0x9f, GO_STRIDE);
    GO_W(0x15, 0);
    GO_W(0x16, full);
    GO_W(0xd4, 0);
    GO_W(0xd5, full);
    GO_W(0x4c, 0);
    GO_W(0x4d, 0);
    GO_W(0xd6, 0);
    GO_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GO_W(off_units[i], 0);
    }
    GO_W(0x28, 0);              /* logic op off */
    GO_W(0x50, 0);              /* flat shading */
    GO_W(0xd3, 0);              /* clear mode off */
    GO_W(0xe7, 1);              /* depth writes off */
    GO_W(0xe8, 0);
    GO_W(0xe9, 0);
    GO_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GO_W(0xd8, 1);              /* colour test ALWAYS */
    GO_W(0xd9, 0);
    GO_W(0xda, 0);
    GO_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GO_W(0xdd, 0);              /* KEEP, KEEP, KEEP */
    GO_W(0xde, 1);              /* depth test ALWAYS */
    GO_W(0xe6, 3);              /* logic op COPY */
    GO_W(0xe2, 0x1d0cu);        /* the PSP SDK default dither matrix */
    GO_W(0xe3, 0xf3e2u);
    GO_W(0xe4, 0x0c1du);
    GO_W(0xe5, 0xe2f3u);
    GO_W(0xdf, 0x32u);          /* source alpha, one minus source alpha, add */
    GO_W(0xe0, 0);
    GO_W(0xe1, 0);
    GO_W(0x21, 1);              /* blending on */
    GO_W(0x20, f->dither);
    GO_W(0x12, 0x0080019cu);    /* through, 8888 colour, float position */
    if (!s->split) {
        GO_W(0x01, vtx);
        GO_W(0x04, (prim << 16) | (per_layer * layers));
    } else {
        for (uint32_t i = 0; i < layers; i++) {
            GO_W(0x01, vtx + i * per_layer * 16u);
            GO_W(0x04, (prim << 16) | per_layer);
        }
    }
    GO_W(0x0f, 0);
    GO_W(0x0c, 0);
#undef GO_W
    return n;
}

/* FNV-1a 64 over the window's 64 result words, each little-endian. */
static uint64_t go_digest(const uint32_t *px)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GO_N; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            h ^= (px[i] >> (8u * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}
/* ==== end of the GE overlap cells ==== */

#define GO_WAIT_POLLS 5000u         /* 5000 x 100 us: a half-second bound per draw */
#define GO_WAIT_POLL_US 100u

static uint32_t s_go_list[GO_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_go_vtx[GO_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_go_win[GO_N];

static uint32_t go_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the 8 KiB colour block at VRAM offset GO_FB_OFFSET. */
static uintptr_t go_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (uintptr_t)((vram | 0x40000000u) + GO_FB_OFFSET);
}

/* One cell: clear the block, write the window's destination pattern, queue the list, wait
   (bounded), read the window back, then the records: `<cell>-draw` (the GE wait outcome, the
   list length and the window digest) and one `<cell>-rN` record per window row. */
static void go_draw(const struct go_shape *s, const struct go_format *f)
{
    static char name[32];
    static char row[48];
    snprintf(name, sizeof(name), "%s-%s", s->name, f->name);
    hle_step(name);
    volatile uint32_t *fb32 = (volatile uint32_t *)go_fb();
    volatile uint16_t *fb16 = (volatile uint16_t *)go_fb();
    for (unsigned i = 0; i < GO_STRIDE * GO_ROWS; i++) {
        fb32[i] = 0u;
    }
    for (uint32_t i = 0; i < GO_N; i++) {
        const uint32_t at = (GO_WY + i / GO_WW) * GO_STRIDE + GO_WX + i % GO_WW;
        if (f->psm == 3u) {
            fb32[at] = go_dst(f->psm, i);
        } else {
            fb16[at] = (uint16_t)go_dst(f->psm, i);
        }
    }
    __asm__ volatile("sync" ::: "memory");
    (void)go_vertices(s, s_go_vtx);
    const uint32_t words = go_list(s, f, go_phys(s_go_vtx), s_go_list);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_go_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GO_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GO_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GO_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GO_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GO_N; i++) {
        const uint32_t at = (GO_WY + i / GO_WW) * GO_STRIDE + GO_WX + i % GO_WW;
        s_go_win[i] = f->psm == 3u ? fb32[at] : (uint32_t)fb16[at];
    }
    const uint64_t digest = go_digest(s_go_win);
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, (uint32_t)idle, (uint32_t)reset_rc, words,
                              (uint32_t)digest, (uint32_t)(digest >> 32)};
    snprintf(row, sizeof(row), "%s-draw", name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 9);
    for (uint32_t y = 0; y < GO_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_go_win[y * GO_WW], GO_WW);
    }
}

static int hle_run(void)
{
    for (uint32_t si = 0; si < GO_SHAPE_COUNT; si++) {
        for (uint32_t fi = 0; fi < GO_FORMAT_COUNT; fi++) {
            go_draw(&go_shapes[si], &go_formats[fi]);
        }
    }
    return 1;
}

#endif /* GE_CASE_OVERLAP */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_CLUT_MIP

/* ==== GE CLUT mip cells (PSP-GE-MIP-002, #2031) ====
 * What TEXMODE bit 8 (sceGuTexMode's multi-CLUT argument) does to an indexed texture's mip
 * levels. Each cell is one display list of project-written command words (no game data) in
 * the ge-mip window: the 16x4 window x 16..31, y 8..11 of a 64x32 8888 colour buffer at VRAM
 * offset GC_FB_OFFSET whose pixels are 0 before the list runs, one through-mode sprite with
 * texture coordinates (0, 0) to (16, 4), REPLACE/RGBA, nearest filtering, clamped, and the
 * level chosen by the constant TEXLEVEL mode (bias = level, as ge-mip's c-bN cells measured).
 *
 * The texture has four levels (64, 32, 16 and 8 texels a side). Level L's texel in column x
 * holds the index gc_base(format) + 4 L + (x & 3), so a pixel names the level sampled even with
 * the bit clear. CLUT entry k is a colour that names k and the table it came from: in an 8888
 * CLUT, R = k & 0xff, G = k >> 8, B = 0x80 for the main table and 0x40 for the background
 * table; in a 4444 CLUT, the raw entry is 0xf000 | k (main) or 0xf800 | k (background), so R,
 * G and B's nibbles carry k's three nibbles and B's top bit the table. Each list first loads
 * `bg_blocks` blocks of the background table, then `main_blocks` blocks of the main table, so
 * an entry the main load did not reach shows the background colour.
 *
 * The cells vary: the bit (off, on); the index format (T4, T8, T16); the CLUT format (8888,
 * 4444); a main load that covers only 16 entries over a full background load; the CLUT start
 * offset (CLUTFORMAT bits 16-20) and index mask (bits 8-15); and three level-0 controls that
 * read entries 256 and up with the bit clear, to see how much of a load the CLUT keeps. The
 * result is the window's first row (the rows are equal: the index depends on x only). */

#define GC_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GC_ZB_OFFSET 0x00110000u   /* depth buffer pointer; depth test and writes are off */
#define GC_STRIDE 64u
#define GC_ROWS 32u
#define GC_WX 16u                  /* window x 16..31, y 8..11 */
#define GC_WY 8u
#define GC_WW 16u
#define GC_WH 4u
#define GC_N 64u
#define GC_LEVELS 4u
#define GC_TEX_BYTES 12288u        /* T16: 64x64 + 32x32 + 16x16 + 8x8 texels of 2 bytes, padded */
#define GC_TABLE_ENTRIES 1024u     /* 4096 bytes of 8888, 2048 of 4444: past the largest load */
#define GC_LIST_WORDS 160u
#define GC_VTX_WORDS 16u

enum { GC_T4 = 4, GC_T8 = 5, GC_T16 = 6 };
enum { GC_C4444 = 2, GC_C8888 = 3 };

/* tex_format: TEXFORMAT's index format; clut_format: CLUTFORMAT bits 0-1; multi: TEXMODE bit
   8; level: the constant level; bg_blocks, main_blocks: LOADCLUT counts (32-byte blocks);
   csa: CLUTFORMAT bits 16-20; mask: CLUTFORMAT bits 8-15 (the shift is 0). */
struct gc_cell {
    const char *name;
    uint8_t tex_format, clut_format, multi, level, bg_blocks, main_blocks, csa, mask;
};

#define GC_FAMILY(prefix, tf, cf, multi, bg, mainb, csa, mask)                         \
    {prefix "-l0", tf, cf, multi, 0u, bg, mainb, csa, mask},                            \
    {prefix "-l1", tf, cf, multi, 1u, bg, mainb, csa, mask},                            \
    {prefix "-l2", tf, cf, multi, 2u, bg, mainb, csa, mask},                            \
    {prefix "-l3", tf, cf, multi, 3u, bg, mainb, csa, mask}

#define GC_CELL_COUNT 47u
static const struct gc_cell gc_cells[GC_CELL_COUNT] = {
    GC_FAMILY("t8-off", GC_T8, GC_C8888, 0u, 0x20u, 0x20u, 0u, 0xffu),
    GC_FAMILY("t8-on", GC_T8, GC_C8888, 1u, 0x20u, 0x20u, 0u, 0xffu),
    GC_FAMILY("t8-on-b40", GC_T8, GC_C8888, 1u, 0x40u, 0x40u, 0u, 0xffu),
    GC_FAMILY("t4-off", GC_T4, GC_C8888, 0u, 0x20u, 0x20u, 0u, 0xffu),
    GC_FAMILY("t4-on", GC_T4, GC_C8888, 1u, 0x20u, 0x20u, 0u, 0xffu),
    GC_FAMILY("t4-on-small", GC_T4, GC_C8888, 1u, 0x20u, 0x02u, 0u, 0xffu),
    GC_FAMILY("c16-t4-on", GC_T4, GC_C4444, 1u, 0x20u, 0x20u, 0u, 0xffu),
    GC_FAMILY("c16-t8-on", GC_T8, GC_C4444, 1u, 0x20u, 0x20u, 0u, 0xffu),
    GC_FAMILY("t4-on-csa1", GC_T4, GC_C8888, 1u, 0x20u, 0x20u, 1u, 0xffu),
    GC_FAMILY("t8-on-mask1f", GC_T8, GC_C8888, 1u, 0x20u, 0x20u, 0u, 0x1fu),
    GC_FAMILY("t16-on", GC_T16, GC_C8888, 1u, 0x20u, 0x20u, 0u, 0xffu),
    {"cap32-csa16-b20", GC_T8, GC_C8888, 0u, 0u, 0x20u, 0x20u, 16u, 0xffu},
    {"cap32-csa16-b40", GC_T8, GC_C8888, 0u, 0u, 0x40u, 0x40u, 16u, 0xffu},
    {"cap16-csa16-b20", GC_T8, GC_C4444, 0u, 0u, 0x20u, 0x20u, 16u, 0xffu},
};
_Static_assert(sizeof(gc_cells) / sizeof(gc_cells[0]) == GC_CELL_COUNT, "GC_CELL_COUNT");

static uint32_t gc_base(uint32_t tex_format)
{
    return tex_format == GC_T4 ? 0u : tex_format == GC_T8 ? 0x10u : 0x20u;
}

static uint32_t gc_side(uint32_t level)
{
    return 64u >> level;
}

/* Buffer width in texels: whole 16-byte rows. */
static uint32_t gc_bufw(uint32_t tex_format, uint32_t level)
{
    const uint32_t min = tex_format == GC_T4 ? 32u : tex_format == GC_T8 ? 16u : 8u;
    const uint32_t side = gc_side(level);
    return side < min ? min : side;
}

/* Bytes of `texels` texels of `tex_format`. */
static uint32_t gc_bytes(uint32_t tex_format, uint32_t texels)
{
    return tex_format == GC_T4 ? texels / 2u : tex_format == GC_T8 ? texels : texels * 2u;
}

static uint32_t gc_level_offset(uint32_t tex_format, uint32_t level)
{
    uint32_t off = 0;
    for (uint32_t l = 0; l < level; l++) {
        off += (gc_bytes(tex_format, gc_bufw(tex_format, l) * gc_side(l)) + 63u) & ~63u;
    }
    return off;
}

/* The texture block for `tex_format`: level L's texel (x, y) = gc_base + 4 L + (x & 3). */
static void gc_texture(uint32_t tex_format, uint8_t *out)
{
    memset(out, 0, GC_TEX_BYTES);
    for (uint32_t l = 0; l < GC_LEVELS; l++) {
        uint8_t *base = out + gc_level_offset(tex_format, l);
        const uint32_t bufw = gc_bufw(tex_format, l);
        for (uint32_t y = 0; y < gc_side(l); y++) {
            for (uint32_t x = 0; x < bufw; x++) {
                const uint32_t index = gc_base(tex_format) + 4u * l + (x & 3u);
                const uint32_t t = y * bufw + x;
                if (tex_format == GC_T4) {
                    base[t / 2u] |= (uint8_t)((index & 0xfu) << ((t & 1u) * 4u));
                } else if (tex_format == GC_T8) {
                    base[t] = (uint8_t)index;
                } else {
                    base[2u * t] = (uint8_t)index;
                    base[2u * t + 1u] = (uint8_t)(index >> 8);
                }
            }
        }
    }
}

static uint32_t s_gc_main32[GC_TABLE_ENTRIES] __attribute__((aligned(64)));
static uint32_t s_gc_bg32[GC_TABLE_ENTRIES] __attribute__((aligned(64)));
static uint16_t s_gc_main16[2u * GC_TABLE_ENTRIES] __attribute__((aligned(64)));
static uint16_t s_gc_bg16[2u * GC_TABLE_ENTRIES] __attribute__((aligned(64)));

static void gc_tables(void)
{
    for (uint32_t k = 0; k < GC_TABLE_ENTRIES; k++) {
        s_gc_main32[k] = 0xff800000u | ((k >> 8) << 8) | (k & 0xffu);
        s_gc_bg32[k] = 0xff400000u | ((k >> 8) << 8) | (k & 0xffu);
    }
    for (uint32_t k = 0; k < 2u * GC_TABLE_ENTRIES; k++) {
        s_gc_main16[k] = (uint16_t)(0xf000u | (k & 0x3ffu));
        s_gc_bg16[k] = (uint16_t)(0xf800u | (k & 0x3ffu));
    }
}

static uint32_t gc_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t gc_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The cell's display list; returns the word count. Every state the draw reads is set. */
static uint32_t gc_list(const struct gc_cell *c, uint32_t vtx, uint32_t tex, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    const uint32_t full = (GC_STRIDE - 1u) | ((GC_ROWS - 1u) << 10);
    const int c16 = c->clut_format == GC_C4444;
    const uint32_t bg = gc_phys(c16 ? (const void *)s_gc_bg16 : (const void *)s_gc_bg32);
    const uint32_t mn = gc_phys(c16 ? (const void *)s_gc_main16 : (const void *)s_gc_main32);
    uint32_t n = 0;
#define GC_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GC_W(0x10, (vtx >> 8) & 0x000f0000u);
    GC_W(0x9c, GC_FB_OFFSET);
    GC_W(0x9d, GC_STRIDE);
    GC_W(0xd2, 3u);
    GC_W(0x9e, GC_ZB_OFFSET);
    GC_W(0x9f, GC_STRIDE);
    GC_W(0x15, 0);
    GC_W(0x16, full);
    GC_W(0xd4, 0);
    GC_W(0xd5, full);
    GC_W(0xd6, 0);
    GC_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GC_W(off_units[i], 0);
    }
    GC_W(0x50, 0);              /* flat shading */
    GC_W(0xd3, 0);              /* clear mode off */
    GC_W(0xe7, 1);              /* depth writes off */
    GC_W(0xe8, 0);
    GC_W(0xe9, 0);
    GC_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GC_W(0xd8, 1);              /* colour test ALWAYS */
    GC_W(0xd9, 0);
    GC_W(0xda, 0);
    GC_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GC_W(0xdd, 0);
    GC_W(0xde, 1);              /* depth test ALWAYS */
    GC_W(0xdf, 0x32u);
    GC_W(0xe0, 0);
    GC_W(0xe1, 0);
    GC_W(0xe6, 3);              /* logic op COPY */
    GC_W(0xcf, 0);
    GC_W(0xcd, 0);
    GC_W(0xce, 0);
    GC_W(0x55, 0xffffffu);
    GC_W(0x58, 0xffu);
    /* The background load, then the main load (CBP, CBPH, LOADCLUT). */
    GC_W(0xb0, bg);
    GC_W(0xb1, (bg >> 8) & 0x000f0000u);
    GC_W(0xc4, c->bg_blocks);
    GC_W(0xb0, mn);
    GC_W(0xb1, (mn >> 8) & 0x000f0000u);
    GC_W(0xc4, c->main_blocks);
    GC_W(0xc5, ((uint32_t)c->csa << 16) | ((uint32_t)c->mask << 8) | c->clut_format);
    GC_W(0x1e, 1);              /* texture on */
    GC_W(0xc0, 0);              /* UV mapping */
    GC_W(0xc2, (3u << 16) | ((uint32_t)c->multi << 8));
    GC_W(0xc3, c->tex_format);
    for (uint32_t l = 0; l < GC_LEVELS; l++) {
        const uint32_t a = tex + gc_level_offset(c->tex_format, l);
        const uint32_t log2 = 6u - l;
        GC_W(0xa0 + l, a);
        GC_W(0xa8 + l, ((a >> 8) & 0x000f0000u) | gc_bufw(c->tex_format, l));
        GC_W(0xb8 + l, (log2 << 8) | log2);
    }
    GC_W(0xc6, 0x004u);         /* nearest, nearest level */
    GC_W(0xc7, 0x101u);         /* clamp u and v */
    GC_W(0xc8, ((uint32_t)c->level << 20) | 1u);   /* constant level, bias = level (4.4) */
    GC_W(0xd0, 0);
    GC_W(0xc9, 0x103u);         /* REPLACE, RGBA */
    GC_W(0xca, 0);
    GC_W(0xcb, 0);              /* texture flush */
    GC_W(0x4c, 0);
    GC_W(0x4d, 0);
    GC_W(0x12, 0x00800183u);    /* through, float uv, float position */
    GC_W(0x01, vtx);
    GC_W(0x04, (6u << 16) | 2u);
    GC_W(0x0f, 0);
    GC_W(0x0c, 0);
#undef GC_W
    return n;
}

#define GC_WAIT_POLLS 5000u         /* 5000 x 100 us: a half-second bound per draw */
#define GC_WAIT_POLL_US 100u

static uint8_t s_gc_tex[GC_TEX_BYTES] __attribute__((aligned(64)));
static uint32_t s_gc_list[GC_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gc_vtx[GC_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_gc_win[GC_N];

/* The uncached mirror of the 8 KiB colour block at VRAM offset GC_FB_OFFSET. */
static volatile uint32_t *gc_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GC_FB_OFFSET);
}

/* One cell: clear the block, queue the list, wait (bounded), read the window back, then the
   records: `<cell>-draw` (the GE wait outcome and the window digest) and `<cell>-r0`, the
   window's first row. */
static void gc_draw(const struct gc_cell *c)
{
    static char row[64];
    hle_step(c->name);
    volatile uint32_t *fb = gc_fb();
    for (unsigned i = 0; i < GC_STRIDE * GC_ROWS; i++) {
        fb[i] = 0u;
    }
    __asm__ volatile("sync" ::: "memory");
    const float x0 = (float)GC_WX, y0 = (float)GC_WY;
    const float verts[10] = {0.0f, 0.0f, x0, y0, 0.0f,
                             16.0f, 4.0f, x0 + (float)GC_WW, y0 + (float)GC_WH, 0.0f};
    for (uint32_t i = 0; i < 10u; i++) {
        s_gc_vtx[i] = gc_fbits(verts[i]);
    }
    gc_texture(c->tex_format, s_gc_tex);
    const uint32_t words = gc_list(c, gc_phys(s_gc_vtx), gc_phys(s_gc_tex), s_gc_list);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gc_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GC_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GC_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GC_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GC_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GC_N; i++) {
        s_gc_win[i] = fb[(GC_WY + i / GC_WW) * GC_STRIDE + GC_WX + i % GC_WW];
    }
    uint64_t digest = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GC_N; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            digest ^= (s_gc_win[i] >> (8u * b)) & 0xffu;
            digest *= 0x100000001b3ull;
        }
    }
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, (uint32_t)idle, (uint32_t)reset_rc, words,
                              (uint32_t)digest, (uint32_t)(digest >> 32)};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 9);
    snprintf(row, sizeof(row), "%s-r0", c->name);
    hle_record(row, "PASS", 0, s_gc_win, GC_WW);
}

static int hle_run(void)
{
    gc_tables();
    for (uint32_t i = 0; i < GC_CELL_COUNT; i++) {
        gc_draw(&gc_cells[i]);
    }
    return 1;
}

#endif /* GE_CASE_CLUT_MIP */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_WEIGHT

/* ==== GE weighted-vertex cells (PSP-GE-WEIGHT-001, #343) ====
 * What the GE does with vertex weights in transform mode: the scale of each weight format, the
 * weight count field, which bone each weight slot selects, and where the components of a weighted
 * vertex sit. Each cell is one display list of project-written command words (no game data):
 * world = view = identity, the ge-light orthographic projection and viewport (screen x = 32 + 32 X,
 * y = 16 + 16 Y on a 64x32 8888 buffer), lighting, texturing, fog, dither, blending, culling and
 * every test off, flat shading, so a pixel is the vertex colour or 0.
 *
 * Sample s (0..15) is a quad (two triangles, six vertices) covering pixel (16 + s, 8) before
 * skinning, with the ge-light corners. Vertex type: weights, 8888 colour, float position. Bone 0
 * is the identity plus a y translation of t0 pixels and weight slot 0 holds 1.0 (u8 0x80, u16
 * 0x8000, float 1.0), so slot 0 carries the quad. The target slot's bone is the zero matrix plus a
 * translation of 16 pixels in y, so that slot moves the quad down by 16 w pixels, w being the
 * weight the GE reads; every other bone is the zero matrix plus 64 pixels, off the window, and its
 * slot holds 0. Read on the model u8 / 128, u16 / 32768, float as is, sample s lands on row
 * 8 + s in every cell below except f32-neg (row 24 - s) and f32-c1 (row 8): any other row, or no
 * pixel, measures a different scale, sign, slot order or vertex layout.
 *
 * The layout written is the PSPSDK one: weights first, then colour, then position, each
 * component aligned to its own element size and the vertex to 4 bytes. The u8 and u16 cells
 * with three and five weights put padding before the colour.
 *
 * Records per cell: `<cell>-draw` (10 words: the GE wait outcome as ge-light, the list length,
 * the vertex type word, the vertex size, the weight count) and the window rows `<cell>-rN`
 * (x 16..31, y 8..24). */

#define GW_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GW_ZB_OFFSET 0x00110000u   /* depth buffer pointer; depth test and writes are off */
#define GW_STRIDE 64u
#define GW_ROWS 32u
#define GW_WX 16u                  /* window x 16..31, y 8..24 */
#define GW_WY 8u
#define GW_WW 16u
#define GW_WH 17u
#define GW_SAMPLES 16u
#define GW_VTX_PER_SAMPLE 6u
#define GW_VTX_COUNT (GW_SAMPLES * GW_VTX_PER_SAMPLE)
#define GW_MAX_VTX_BYTES 48u       /* eight float weights, colour, float position */
#define GW_BONES 8u
#define GW_LIST_WORDS 224u
#define GW_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per draw */
#define GW_WAIT_POLL_US 100u

enum { GW_U8 = 1, GW_U16 = 2, GW_F32 = 3 };

/* fmt: VTYPE bits 9-10; count: weights per vertex; target: the slot whose bone moves the quad
   (0: none); base, step: the target weight of sample s is base + step s, raw for u8 and u16 and
   in sixteenths for float; t0: bone 0's y translation in pixels. */
struct gw_cell {
    const char *name;
    uint8_t fmt, count, target;
    int32_t base, step, t0;
};

#define GW_CELL_COUNT 16u
static const struct gw_cell gw_cells[GW_CELL_COUNT] = {
    {"f32-w1", GW_F32, 2u, 1u, 0, 1, 0},
    {"u8-w1", GW_U8, 2u, 1u, 0, 8, 0},
    {"u16-w1", GW_U16, 2u, 1u, 0, 0x800, 0},
    {"u8-hi", GW_U8, 2u, 1u, 0x80, 8, -16},
    {"u16-hi", GW_U16, 2u, 1u, 0x8000, 0x800, -16},
    {"f32-neg", GW_F32, 2u, 1u, 0, -1, 16},
    {"f32-c1", GW_F32, 1u, 0u, 0, 0, 0},
    {"f32-c3", GW_F32, 3u, 2u, 0, 1, 0},
    {"f32-c4", GW_F32, 4u, 3u, 0, 1, 0},
    {"f32-c5", GW_F32, 5u, 4u, 0, 1, 0},
    {"f32-c6", GW_F32, 6u, 5u, 0, 1, 0},
    {"f32-c7", GW_F32, 7u, 6u, 0, 1, 0},
    {"f32-c8", GW_F32, 8u, 7u, 0, 1, 0},
    {"u8-c3", GW_U8, 3u, 2u, 0, 8, 0},
    {"u8-c5", GW_U8, 5u, 4u, 0, 8, 0},
    {"u16-c3", GW_U16, 3u, 2u, 0, 0x800, 0},
};

static uint8_t s_gw_vtx[GW_VTX_COUNT * GW_MAX_VTX_BYTES] __attribute__((aligned(64)));
static uint32_t s_gw_list[GW_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gw_win[GW_WW * GW_WH];

static uint32_t gw_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t gw_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the 8 KiB colour block at VRAM offset GW_FB_OFFSET. */
static volatile uint32_t *gw_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GW_FB_OFFSET);
}

static uint32_t gw_weight_bytes(const struct gw_cell *c)
{
    return c->count * (c->fmt == GW_F32 ? 4u : c->fmt == GW_U16 ? 2u : 1u);
}

static uint32_t gw_colour_offset(const struct gw_cell *c)
{
    return (gw_weight_bytes(c) + 3u) & ~3u;
}

static uint32_t gw_vertex_size(const struct gw_cell *c)
{
    return gw_colour_offset(c) + 4u + 12u;
}

static void gw_put_weight(uint8_t *v, const struct gw_cell *c, uint32_t slot, int32_t raw)
{
    if (c->fmt == GW_F32) {
        const uint32_t bits = gw_fbits((float)raw / 16.0f);
        memcpy(v + 4u * slot, &bits, 4u);
    } else if (c->fmt == GW_U16) {
        const uint16_t half = (uint16_t)raw;
        memcpy(v + 2u * slot, &half, 2u);
    } else {
        v[slot] = (uint8_t)raw;
    }
}

/* Every sample's six vertices for cell c; returns the vertex size. */
static uint32_t gw_vertices(const struct gw_cell *c)
{
    static const float corner[GW_VTX_PER_SAMPLE][2] = {
        {-0.375f, -0.375f}, {0.625f, -0.375f}, {-0.375f, 0.625f},
        {-0.375f, 0.625f}, {0.625f, -0.375f}, {0.625f, 0.625f},
    };
    const uint32_t size = gw_vertex_size(c);
    const uint32_t coff = gw_colour_offset(c);
    const int32_t one = c->fmt == GW_F32 ? 16 : c->fmt == GW_U16 ? 0x8000 : 0x80;
    memset(s_gw_vtx, 0, sizeof(s_gw_vtx));
    for (uint32_t s = 0; s < GW_SAMPLES; s++) {
        const uint32_t colour = 0xff000000u | (0x30u << 16) | (0xc0u << 8) | (0x10u * s + 0x0fu);
        const float px = (float)(GW_WX + s);
        const float py = (float)GW_WY;
        for (uint32_t k = 0; k < GW_VTX_PER_SAMPLE; k++) {
            uint8_t *v = s_gw_vtx + (s * GW_VTX_PER_SAMPLE + k) * size;
            gw_put_weight(v, c, 0u, one);
            if (c->target != 0u) {
                gw_put_weight(v, c, c->target, c->base + c->step * (int32_t)s);
            }
            memcpy(v + coff, &colour, 4u);
            const float pos[3] = {(px + corner[k][0] - 32.0f) / 32.0f,
                                  (py + corner[k][1] - 16.0f) / 16.0f, 0.0f};
            memcpy(v + coff + 4u, pos, sizeof(pos));
        }
    }
    return size;
}

/* The draw's display list for vertex words at `vtx` (physical address); returns the word count.
   Every state the draw reads is set. */
static uint32_t gw_list(const struct gw_cell *c, uint32_t vtx, uint32_t vtype, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    static const float ident43[12] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    static const float proj[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                   0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const uint32_t full = (GW_STRIDE - 1u) | ((GW_ROWS - 1u) << 10);
    uint32_t n = 0;
#define GW_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GW_W(0x10, (vtx >> 8) & 0x000f0000u);
    GW_W(0x9c, GW_FB_OFFSET);
    GW_W(0x9d, GW_STRIDE);
    GW_W(0xd2, 3u);             /* 8888 */
    GW_W(0x9e, GW_ZB_OFFSET);
    GW_W(0x9f, GW_STRIDE);
    GW_W(0x15, 0);
    GW_W(0x16, full);
    GW_W(0xd4, 0);
    GW_W(0xd5, full);
    GW_W(0xd6, 0);
    GW_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GW_W(off_units[i], 0);  /* lighting, culling, texturing, fog, dither, blending, tests */
    }
    GW_W(0x1e, 0);              /* texture off */
    GW_W(0xc9, 0);
    GW_W(0x50, 0);              /* flat shading */
    GW_W(0xd3, 0);              /* clear mode off */
    GW_W(0xe7, 1);              /* depth writes off */
    GW_W(0xe8, 0);
    GW_W(0xe9, 0);
    GW_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GW_W(0xd8, 1);              /* colour test ALWAYS */
    GW_W(0xd9, 0);
    GW_W(0xda, 0);
    GW_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GW_W(0xdd, 0);              /* KEEP, KEEP, KEEP */
    GW_W(0xde, 1);              /* depth test ALWAYS */
    GW_W(0xdf, 0x32u);
    GW_W(0xe0, 0);
    GW_W(0xe1, 0);
    GW_W(0xe6, 3);              /* logic op COPY */
    GW_W(0xcf, 0);
    GW_W(0xcd, 0);
    GW_W(0xce, 0);
    GW_W(0x53, 0);              /* MATERIALUPDATE: vertex colour is the only colour source */
    GW_W(0x2c, gw_fbits(1.0f) >> 8);   /* morph weight 0; one morph target */
    /* Bones: 0 is the identity plus t0 pixels in y; the target slot's bone is the zero matrix
       plus 16 pixels (one clip unit); every other bone the zero matrix plus 64 pixels. */
    GW_W(0x2a, 0);
    for (uint32_t b = 0; b < GW_BONES; b++) {
        float m[12] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 4.0f, 0.0f};
        if (b == 0u) {
            memcpy(m, ident43, sizeof(m));
            m[10] = (float)c->t0 / 16.0f;
        } else if (c->target != 0u && b == c->target) {
            m[10] = 1.0f;
        }
        for (uint32_t i = 0; i < 12u; i++) {
            GW_W(0x2b, gw_fbits(m[i]) >> 8);
        }
    }
    GW_W(0x3a, 0);
    for (uint32_t i = 0; i < 12u; i++) {
        GW_W(0x3b, gw_fbits(ident43[i]) >> 8);
    }
    GW_W(0x3c, 0);
    for (uint32_t i = 0; i < 12u; i++) {
        GW_W(0x3d, gw_fbits(ident43[i]) >> 8);
    }
    GW_W(0x3e, 0);
    for (uint32_t i = 0; i < 16u; i++) {
        GW_W(0x3f, gw_fbits(proj[i]) >> 8);
    }
    GW_W(0x42, gw_fbits(32.0f) >> 8);   /* viewport: x = 32 + 32 X, y = 16 + 16 Y */
    GW_W(0x43, gw_fbits(16.0f) >> 8);
    GW_W(0x44, 0);
    GW_W(0x45, gw_fbits(2048.0f) >> 8);
    GW_W(0x46, gw_fbits(2048.0f) >> 8);
    GW_W(0x47, gw_fbits(32768.0f) >> 8);
    GW_W(0x4c, (2048u - 32u) << 4);
    GW_W(0x4d, (2048u - 16u) << 4);
    GW_W(0x12, vtype);
    GW_W(0x01, vtx);
    GW_W(0x04, (3u << 16) | GW_VTX_COUNT);   /* triangles */
    GW_W(0x0f, 0);
    GW_W(0x0c, 0);
#undef GW_W
    return n;
}

/* One cell: build the vertices, clear the block, queue the list, wait (bounded), read the
   window back, then the `-draw` record and one `-rN` record per window row. */
static void gw_draw(const struct gw_cell *c)
{
    static char row[48];
    hle_step(c->name);
    const uint32_t size = gw_vertices(c);
    /* Transform mode: 8888 colour (bits 2-4 = 7), float position (bits 7-8 = 3), the weight
       format in bits 9-10 and the weight count less one in bits 14-16. */
    const uint32_t vtype = (7u << 2) | (3u << 7) | ((uint32_t)c->fmt << 9) |
                           ((uint32_t)(c->count - 1u) << 14);
    volatile uint32_t *fb = gw_fb();
    for (unsigned i = 0; i < GW_STRIDE * GW_ROWS; i++) {
        fb[i] = 0u;
    }
    __asm__ volatile("sync" ::: "memory");
    const uint32_t words = gw_list(c, gw_phys(s_gw_vtx), vtype, s_gw_list);
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gw_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GW_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GW_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GW_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GW_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GW_WW * GW_WH; i++) {
        s_gw_win[i] = fb[(GW_WY + i / GW_WW) * GW_STRIDE + GW_WX + i % GW_WW];
    }
    const uint32_t draw[10] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                               elapsed, (uint32_t)idle, (uint32_t)reset_rc, words, vtype, size,
                               c->count};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 10);
    for (uint32_t y = 0; y < GW_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", c->name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_gw_win[y * GW_WW], GW_WW);
    }
}

static int hle_run(void)
{
    for (uint32_t i = 0; i < GW_CELL_COUNT; i++) {
        gw_draw(&gw_cells[i]);
    }
    return 1;
}

#endif /* GE_CASE_WEIGHT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_RTT

/* ==== GE render-to-texture cells (PSP-GE-RTT-001, #343) ====
 * What a texture fetch sees of a framebuffer the GE has just drawn into: whether the GE
 * rendering into a VRAM region makes a later fetch from that region read the new pixels, and
 * what TEXFLUSH (0xcb) and TEXSYNC (0xcc) change about it. Each cell is one display list of
 * project-written command words (no game data), in through mode, with blending and every test
 * off, depth writes off, flat shading, so a pixel is the texel or the colour drawn.
 *
 * Layout. B is the colour buffer at VRAM offset GRT_B_OFFSET, 64x32 8888, stride 64. T is the
 * render target and the texture at VRAM offset GRT_T_OFFSET, 64x16 texels, stride 64: the
 * texture words point at the VRAM base plus that offset, size 64x16, format 8888 (3) or 5650 (0),
 * REPLACE/RGBA, nearest filtering, clamped, TEXMODE 0, constant level 0. The CPU writes both
 * through the uncached VRAM mirror. Before every cell it fills T's first 16x4 texels with the
 * pattern P0 and clears B to 0, then `sync` and a data-cache write-back. P0 in 8888 is
 * texel (x, y) = 0xff000000 | 0x11 << 16 | 16 y << 8 | 4 x; in 5650 it is the 16-bit value
 * (x << 11) | (y << 5) | 0x1f.
 *
 * Operations (each cell's list is the shared state words, one TEXFLUSH, the operations in
 * order, then FINISH and END):
 *   RENDER      set the framebuffer pointer and stride to T, the drawing region and the scissor to
 *               64x16 (and the pixel format to T's), one untextured flat sprite over x 0..16,
 *               y 0..4 of colour C1 = 0xff2080e0 (ABGR), then the framebuffer, region, scissor and
 *               format back to B (64x32, 8888).
 *   SAMPLE(r)   one textured sprite into B over x 16..31, y r..r+4, texture coordinates (0, 0) to
 *               (16, 4) read from T.
 *   TEXFLUSH    command 0xcb, data 0.        TEXSYNC    command 0xcc, data 0.
 * The cells: cpu = SAMPLE(8) (on the model B rows 8..11 read P0); flush = RENDER, TEXFLUSH,
 * SAMPLE(8); noflush = RENDER, SAMPLE(8); warm-noflush = SAMPLE(8), RENDER, SAMPLE(16);
 * warm-flush = SAMPLE(8), RENDER, TEXFLUSH, SAMPLE(16); warm-texsync = SAMPLE(8), RENDER,
 * TEXSYNC, SAMPLE(16); warm-both = SAMPLE(8), RENDER, TEXSYNC, TEXFLUSH, SAMPLE(16); 565-flush
 * and 565-warm-noflush are flush and warm-noflush with T a 5650 target (format word 0xd2 = 0
 * while drawing into T, 3 for B) sampled as 5650.
 *
 * List words: the shared state words and the opening TEXFLUSH are 62, FINISH and END 2, RENDER
 * 18, SAMPLE 4, TEXFLUSH or TEXSYNC 1; the longest cell (warm-both) is 92 words.
 *
 * Records per cell: `<cell>-draw` (10 words: the GE wait outcome as ge-weight, the list length,
 * T's format word (0 = 8888, 1 = 5650), the number of SAMPLE operations and a bitmask of the
 * operation kinds used, bit k set for kind k: 1 RENDER, 2 SAMPLE(8), 3 SAMPLE(16), 4 TEXFLUSH,
 * 5 TEXSYNC), `<cell>-t0` (T's first row, x 0..15, read back by the CPU after the list: 8888
 * words, or the 16-bit texels zero-extended for the 5650 cells) and the window rows
 * `<cell>-rN` (B's x 16..31, y 8..19, N = 0..11). */

#define GRT_B_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GRT_Z_OFFSET 0x00110000u   /* depth buffer pointer; depth test and writes are off */
#define GRT_T_OFFSET 0x00120000u   /* render target and texture, stride 64, 16 rows */
#define GRT_STRIDE 64u
#define GRT_B_ROWS 32u
#define GRT_T_ROWS 16u
#define GRT_WX 16u                 /* window x 16..31, y 8..19 */
#define GRT_WY 8u
#define GRT_WW 16u
#define GRT_WH 12u
#define GRT_OPS 6u                 /* operation slots per cell; the list ends at the first GRT_END */
#define GRT_VTX_SLOT 10u           /* words per operation slot: a textured sprite is 2 x 5 */
#define GRT_VTX_WORDS (GRT_OPS * GRT_VTX_SLOT)
/* 62 shared + 2 end + RENDER 18 + 2 SAMPLE 8 + 2 (TEXSYNC, TEXFLUSH) = 92 at most; room to spare. */
#define GRT_LIST_WORDS 128u
#define GRT_WAIT_POLLS 5000u       /* 5000 x 100 us: a half-second bound per draw */
#define GRT_WAIT_POLL_US 100u
#define GRT_C1 0xff2080e0u

enum { GRT_END = 0, GRT_RENDER = 1, GRT_SAMPLE8 = 2, GRT_SAMPLE16 = 3, GRT_TEXFLUSH = 4,
       GRT_TEXSYNC = 5 };

/* t565: T is a 5650 target and texture; ops: the operations in order, GRT_END after the last. */
struct grt_cell {
    const char *name;
    uint8_t t565;
    uint8_t ops[GRT_OPS];
};

#define GRT_CELL_COUNT 9u
static const struct grt_cell grt_cells[GRT_CELL_COUNT] = {
    {"cpu", 0u, {GRT_SAMPLE8}},
    {"flush", 0u, {GRT_RENDER, GRT_TEXFLUSH, GRT_SAMPLE8}},
    {"noflush", 0u, {GRT_RENDER, GRT_SAMPLE8}},
    {"warm-noflush", 0u, {GRT_SAMPLE8, GRT_RENDER, GRT_SAMPLE16}},
    {"warm-flush", 0u, {GRT_SAMPLE8, GRT_RENDER, GRT_TEXFLUSH, GRT_SAMPLE16}},
    {"warm-texsync", 0u, {GRT_SAMPLE8, GRT_RENDER, GRT_TEXSYNC, GRT_SAMPLE16}},
    {"warm-both", 0u, {GRT_SAMPLE8, GRT_RENDER, GRT_TEXSYNC, GRT_TEXFLUSH, GRT_SAMPLE16}},
    {"565-flush", 1u, {GRT_RENDER, GRT_TEXFLUSH, GRT_SAMPLE8}},
    {"565-warm-noflush", 1u, {GRT_SAMPLE8, GRT_RENDER, GRT_SAMPLE16}},
};
_Static_assert(sizeof(grt_cells) / sizeof(grt_cells[0]) == GRT_CELL_COUNT, "GRT_CELL_COUNT");

static uint32_t s_grt_vtx[GRT_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_grt_list[GRT_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_grt_win[GRT_WW * GRT_WH];
static uint32_t s_grt_t0[GRT_WW];

static uint32_t grt_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t grt_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the VRAM block at `offset`. */
static uintptr_t grt_mirror(uint32_t offset)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (uintptr_t)((vram | 0x40000000u) + offset);
}

/* T's physical address: the VRAM base plus GRT_T_OFFSET. */
static uint32_t grt_tex_phys(void)
{
    return ((uint32_t)(uintptr_t)sceGeEdramGetAddr() & 0x0fffffffu) + GRT_T_OFFSET;
}

/* The pattern P0 in T's first 16x4 texels and zero in B, through the uncached mirror. */
static void grt_prepare(const struct grt_cell *c)
{
    volatile uint32_t *b = (volatile uint32_t *)grt_mirror(GRT_B_OFFSET);
    for (unsigned i = 0; i < GRT_STRIDE * GRT_B_ROWS; i++) {
        b[i] = 0u;
    }
    volatile uint32_t *t32 = (volatile uint32_t *)grt_mirror(GRT_T_OFFSET);
    volatile uint16_t *t16 = (volatile uint16_t *)grt_mirror(GRT_T_OFFSET);
    for (uint32_t y = 0; y < 4u; y++) {
        for (uint32_t x = 0; x < 16u; x++) {
            if (c->t565) {
                t16[y * GRT_STRIDE + x] = (uint16_t)((x << 11) | (y << 5) | 0x1fu);
            } else {
                t32[y * GRT_STRIDE + x] =
                    0xff000000u | (0x11u << 16) | ((16u * y) << 8) | (4u * x);
            }
        }
    }
    __asm__ volatile("sync" ::: "memory");
}

/* Operation slot `slot`'s vertices: the flat sprite (colour, x, y, z; two vertices) over x 0..16,
   y 0..4, or the textured sprite (u, v, x, y, z) into B over x 16..31, y row..row+4. */
static void grt_vertices_render(uint32_t slot)
{
    uint32_t *v = s_grt_vtx + slot * GRT_VTX_SLOT;
    v[0] = GRT_C1;
    v[1] = grt_fbits(0.0f);
    v[2] = grt_fbits(0.0f);
    v[3] = grt_fbits(0.0f);
    v[4] = GRT_C1;
    v[5] = grt_fbits(16.0f);
    v[6] = grt_fbits(4.0f);
    v[7] = grt_fbits(0.0f);
}

static void grt_vertices_sample(uint32_t slot, uint32_t row)
{
    const float f[10] = {0.0f, 0.0f, (float)GRT_WX, (float)row, 0.0f,
                         16.0f, 4.0f, (float)(GRT_WX + 16u), (float)(row + 4u), 0.0f};
    uint32_t *v = s_grt_vtx + slot * GRT_VTX_SLOT;
    for (uint32_t i = 0; i < 10u; i++) {
        v[i] = grt_fbits(f[i]);
    }
}

/* The cell's display list; returns the word count. Every state the draws read is set. */
static uint32_t grt_list(const struct grt_cell *c, uint32_t vtx, uint32_t tex, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    const uint32_t full_b = (GRT_STRIDE - 1u) | ((GRT_B_ROWS - 1u) << 10);
    const uint32_t full_t = (GRT_STRIDE - 1u) | ((GRT_T_ROWS - 1u) << 10);
    uint32_t n = 0;
#define GRT_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GRT_W(0x10, (vtx >> 8) & 0x000f0000u);
    GRT_W(0x9c, GRT_B_OFFSET);
    GRT_W(0x9d, GRT_STRIDE);
    GRT_W(0xd2, 3u);            /* 8888 */
    GRT_W(0x9e, GRT_Z_OFFSET);
    GRT_W(0x9f, GRT_STRIDE);
    GRT_W(0x15, 0);
    GRT_W(0x16, full_b);
    GRT_W(0xd4, 0);
    GRT_W(0xd5, full_b);
    GRT_W(0xd6, 0);
    GRT_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GRT_W(off_units[i], 0); /* lighting, culling, texturing, fog, dither, blending, tests */
    }
    GRT_W(0x1e, 0);             /* texture off */
    GRT_W(0x50, 0);             /* flat shading */
    GRT_W(0xd3, 0);             /* clear mode off */
    GRT_W(0xe7, 1);             /* depth writes off */
    GRT_W(0xe8, 0);
    GRT_W(0xe9, 0);
    GRT_W(0xdb, 0x00ff0001u);   /* alpha test ALWAYS */
    GRT_W(0xd8, 1);             /* colour test ALWAYS */
    GRT_W(0xd9, 0);
    GRT_W(0xda, 0);
    GRT_W(0xdc, 0x00ff0001u);   /* stencil test ALWAYS */
    GRT_W(0xdd, 0);             /* KEEP, KEEP, KEEP */
    GRT_W(0xde, 1);             /* depth test ALWAYS */
    GRT_W(0xdf, 0x32u);
    GRT_W(0xe0, 0);
    GRT_W(0xe1, 0);
    GRT_W(0xe6, 3);             /* logic op COPY */
    GRT_W(0xcf, 0);
    GRT_W(0xcd, 0);
    GRT_W(0xce, 0);
    GRT_W(0x53, 0);             /* MATERIALUPDATE: vertex colour is the only colour source */
    GRT_W(0x55, 0xffffffu);
    GRT_W(0x58, 0xffu);
    GRT_W(0xc0, 0);             /* UV mapping */
    GRT_W(0xc2, 0);             /* TEXMODE 0 */
    GRT_W(0xc3, c->t565 ? 0u : 3u);   /* texture format: 5650 or 8888 */
    GRT_W(0xa0, tex);
    GRT_W(0xa8, GRT_STRIDE | ((tex >> 24) << 16));
    GRT_W(0xb8, (4u << 8) | 6u);      /* 64 x 16 */
    GRT_W(0xc6, 0x004u);        /* nearest, nearest level */
    GRT_W(0xc7, 0x101u);        /* clamp u and v */
    GRT_W(0xc8, 1u);            /* constant level 0 */
    GRT_W(0xd0, 0);
    GRT_W(0xc9, 0x103u);        /* REPLACE, RGBA */
    GRT_W(0xca, 0);
    GRT_W(0x4c, 0);
    GRT_W(0x4d, 0);
    GRT_W(0xcb, 0);             /* texture flush: no list inherits texture-cache contents */
    for (uint32_t i = 0; i < GRT_OPS && c->ops[i] != GRT_END; i++) {
        const uint32_t op = c->ops[i];
        const uint32_t v = vtx + 4u * GRT_VTX_SLOT * i;
        if (op == GRT_RENDER) {
            grt_vertices_render(i);
            GRT_W(0x9c, GRT_T_OFFSET);
            GRT_W(0x9d, GRT_STRIDE);
            GRT_W(0xd2, c->t565 ? 0u : 3u);
            GRT_W(0x15, 0);
            GRT_W(0x16, full_t);
            GRT_W(0xd4, 0);
            GRT_W(0xd5, full_t);
            GRT_W(0x1e, 0);
            GRT_W(0x12, 0x0080019cu);   /* through, 8888 colour, float position */
            GRT_W(0x01, v);
            GRT_W(0x04, (6u << 16) | 2u);   /* sprite */
            GRT_W(0x9c, GRT_B_OFFSET);
            GRT_W(0x9d, GRT_STRIDE);
            GRT_W(0xd2, 3u);
            GRT_W(0x15, 0);
            GRT_W(0x16, full_b);
            GRT_W(0xd4, 0);
            GRT_W(0xd5, full_b);
        } else if (op == GRT_SAMPLE8 || op == GRT_SAMPLE16) {
            grt_vertices_sample(i, op == GRT_SAMPLE8 ? 8u : 16u);
            GRT_W(0x1e, 1);             /* texture on */
            GRT_W(0x12, 0x00800183u);   /* through, float uv, float position */
            GRT_W(0x01, v);
            GRT_W(0x04, (6u << 16) | 2u);
        } else if (op == GRT_TEXFLUSH) {
            GRT_W(0xcb, 0);
        } else if (op == GRT_TEXSYNC) {
            GRT_W(0xcc, 0);
        }
    }
    GRT_W(0x0f, 0);
    GRT_W(0x0c, 0);
#undef GRT_W
    return n;
}

/* One cell: prepare T and B, build the list, queue it, wait (bounded), read T's first row and
   the window back, then the `-draw`, `-t0` and `-rN` records. */
static void grt_draw(const struct grt_cell *c)
{
    static char row[64];
    hle_step(c->name);
    grt_prepare(c);
    const uint32_t words = grt_list(c, grt_phys(s_grt_vtx), grt_tex_phys(), s_grt_list);
    uint32_t samples = 0;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < GRT_OPS && c->ops[i] != GRT_END; i++) {
        mask |= 1u << c->ops[i];
        samples += c->ops[i] == GRT_SAMPLE8 || c->ops[i] == GRT_SAMPLE16;
    }
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_grt_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; i < GRT_WAIT_POLLS; i++) {
        list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GRT_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int reset_rc = 0;
    if (!idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GRT_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GRT_WAIT_POLL_US);
        }
    }
    volatile uint32_t *b = (volatile uint32_t *)grt_mirror(GRT_B_OFFSET);
    volatile uint32_t *t32 = (volatile uint32_t *)grt_mirror(GRT_T_OFFSET);
    volatile uint16_t *t16 = (volatile uint16_t *)grt_mirror(GRT_T_OFFSET);
    for (uint32_t i = 0; i < GRT_WW; i++) {
        s_grt_t0[i] = c->t565 ? (uint32_t)t16[i] : t32[i];
    }
    for (uint32_t i = 0; i < GRT_WW * GRT_WH; i++) {
        s_grt_win[i] = b[(GRT_WY + i / GRT_WW) * GRT_STRIDE + GRT_WX + i % GRT_WW];
    }
    const uint32_t draw[10] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                               elapsed, (uint32_t)idle, (uint32_t)reset_rc, words,
                               (uint32_t)c->t565, samples, mask};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, qid < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT", (uint32_t)qid, draw, 10);
    snprintf(row, sizeof(row), "%s-t0", c->name);
    hle_record(row, "PASS", 0, s_grt_t0, GRT_WW);
    for (uint32_t y = 0; y < GRT_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", c->name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_grt_win[y * GRT_WW], GRT_WW);
    }
}

/* A refused launch (gs_scanout_refusal): every cell's records as SKIP, with their usual word
   counts (all 0) and `refusal` as the result. */
static void grt_refuse(uint32_t refusal)
{
    static char row[64];
    static const uint32_t zero[GRT_WW];
    for (uint32_t i = 0; i < GRT_CELL_COUNT; i++) {
        snprintf(row, sizeof(row), "%s-draw", grt_cells[i].name);
        hle_record(row, "SKIP", refusal, zero, 10);
        snprintf(row, sizeof(row), "%s-t0", grt_cells[i].name);
        hle_record(row, "SKIP", refusal, zero, GRT_WW);
        for (uint32_t y = 0; y < GRT_WH; y++) {
            snprintf(row, sizeof(row), "%s-r%u", grt_cells[i].name, (unsigned int)y);
            hle_record(row, "SKIP", refusal, zero, GRT_WW);
        }
    }
}

static int hle_run(void)
{
    const uint32_t refusal = gs_scanout_refusal();
    if (refusal != 0u) {
        grt_refuse(refusal);
        return 1;
    }
    for (uint32_t i = 0; i < GRT_CELL_COUNT; i++) {
        grt_draw(&grt_cells[i]);
    }
    return 1;
}

#endif /* GE_CASE_RTT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_RASTER_BOUNDS

#include <pspdisplay.h>

/* ==== GE raster bounds cells (PSP-GE-RASTER-002, #2193) ====
 * Whether the GE bounds a colour write by the frame-buffer stride (fbw) and a depth write by
 * the depth-buffer width (zbw), or forms y * stride + x and so writes on into the next row, and
 * whether a depth-only clear honours the scissor. Each cell is one display list of
 * project-written command words (no game data): through mode, float positions, 8888 vertex
 * colour, no texture, every per-fragment unit off unless the cell says otherwise, the drawing
 * region x 0..511, y 0..271 and the scissor x 0..sx1, y 0..271.
 *
 *   raster-512-x511      8888, fbw 512: a sprite x 0..512, rows 0..15. Are columns 480..511
 *                        drawn?
 *   raster-500-x511      8888, fbw 500: the same sprite. Columns 500..511 of row y are,
 *                        linearly, row y + 1's columns 0..11, so row 16's columns 0..11 are
 *                        drawn only if the write runs on linearly.
 *   raster-256-x479      8888, fbw 256, scissor x 0..479: a sprite x 0..512, rows 100..109.
 *                        Row 110's columns 0..223 are drawn only if the write runs on linearly.
 *   depth-zbw256-past    5650, fbw 512, zbw 256: a depth-only clear of 512x272 to 0x4000, then,
 *                        with the depth test on (ALWAYS) and depth writes on, a sprite at depth
 *                        0x0100 over x 256..511, rows 0..9. Depth rows 1..10, columns 0..255
 *                        read 0x0100 only if the depth write runs on linearly.
 *   depth-clear-scissor  5650, fbw 512, zbw 512, scissor x 0..99: a depth-only clear of 512x272
 *                        to 0x4000. Depth at x 100..511 changes only if the clear ignores the
 *                        scissor.
 *
 * Layout: a 0x44000-byte colour block at VRAM offset GRB_FB_OFFSET and a 0x44000-byte depth
 * block directly after it at GRB_ZB_OFFSET (bits 6 and 13 clear, low 14 bits zero), each large
 * enough for 512x272 at 16 bits and for every linear overrun the cells can make. The probe
 * copies the whole 0x88000 bytes to RAM before the first cell and writes them back after the
 * last. Before every cell the CPU fills both blocks with GRB_FILL through the uncached mirror.
 * Colour is read through the plain uncached mirror; depth through the uncached 0x04200000
 * mirror, which presents the GE's depth layout linearly (PSP-VRAM-MIRROR-001: the GE stores the
 * depth of (x, y) at (zbp + 2 (y * zbw + x)) ^ 0x2040). Every list is queued with a GE context
 * (PspGeListArgs), so the GE driver restores the GE state after a list that ends (after a
 * sceGeBreak(1) reset that is not established).
 *
 * The block is not free in the XMB context: the XMB keeps live data in 0x110000..0x13ffff, and
 * saving and restoring the block does not help, because the XMB reads it while the probe has it
 * filled (#3343: a 2026-11-30 launch of ge-aa-line in the XMB context faulted the XMB's graphics
 * thread on a word of its fill there, and the console froze later). The case therefore draws only
 * when no framebuffer is scanned out (standalone PSPLink after a soft reset, this project's game
 * context, as PSP-CPU-TIMING-001 recorded); before that rule it refused that context and drew
 * only in the XMB, where its measured run took place. A VSH write into the block would show in a
 * read's "other" count and could be taken for a GE overrun. No cell is known to be riskier than
 * another, so their order is free.
 *
 * Before touching VRAM the probe reads the display buffer (sceDisplayGetFrameBuf) and records
 * `display-check` (9 words: the call's result, the display address, buffer width and pixel
 * format, the address's VRAM offset (bits 21 and above, the cached/uncached and mirror bits,
 * masked off), the display span in bytes (width x 272 x 2, or x 4 for 8888), refuse | overlap << 1
 * (refuse: a framebuffer is scanned out or the display could not be read; overlap, a diagnostic:
 * that span overlaps 0x110000..0x197fff; before #3343 this word was the overlap-or-unreadable flag
 * alone), whether the GE went idle, and the idle polls used). It then waits, bounded, for the
 * whole GE to read idle (sceGeDrawSync(1)) with nothing of its own queued, and only then saves the
 * block. If it refuses, or the GE never idles, `display-check` is SKIP and every later record is
 * SKIP with its usual word count (all 0) and the display address as its result: the probe touches
 * no VRAM and queues nothing.
 *
 * Records per cell: `<cell>-draw` (9 words: qid, the probe's own list's last peek
 * (sceGeListSync(qid, 1)), the whole GE's sceGeDrawSync(1) after the wait, elapsed us, how the
 * wait ended (GRB_WAIT_*), the sceGeBreak(1) result (0 unless the deadline passed), the list
 * length, fbw and zbw; after a sceGeBreak(1) reset, word 2 is the whole GE's state after the
 * reset's bounded idle wait, and when the GE is still busy no later list is queued: every later
 * cell's records are SKIP with result GRB_SKIP_WEDGED, and the block is still restored), then the
 * cell's reads of grb_reads in order. A summary read
 * `<cell>-<read>` covers `rows` rows from row0 of the columns col0 .. col0 + cols - 1 at the
 * buffer's stride (fbw for colour, zbw for depth), or the whole block as one run when rows is 0, and holds 8 words: the pixel count; the counts
 * equal to the drawn value (colour 0xff00ff00 in 8888 and 0x07e0 in 5650, depth 0x0100), to the
 * cleared value (colour 0xff0000ff and 0x001f, which only a clear that wrote colour leaves;
 * depth 0x4000), to the fill (0x5a5a5a5a, or 0x5a5a at 16 bits) and to anything else (8888
 * colour compares the RGB bytes only: its alpha byte is the stencil byte, which a draw with
 * the stencil test off leaves as it was, as a development run of ge-depth-round showed: PSP-3000,
 * XMB context, 2026-11-12 boot 195, built from 24acc82e, not a recorded result); the
 * first other value and its index in the read (0 and 0xffffffff when none); and the read's
 * first pixel. A raw read holds the 16 pixels from (row0, col0), zero-extended. After the last
 * cell, `vram-restore` (2 words: the words written back and how many do not read back as
 * saved). */

/* 0x110000, not the 0x100000 the other GE cases use: on a development run (PSP-3000, XMB context,
 * 2026-11-12 boot 194, the block still at 0x100000) the XMB's display buffer was
 * at VRAM 0x88000 (512 wide, 8888, 0x88000 bytes, to 0x10ffff), which overlapped a block at
 * 0x100000, so display-check skipped every cell. This block clears both XMB buffers (0x0 and
 * 0x88000) and ends at 0x197fff, inside the 2 MiB of VRAM. */
#define GRB_FB_OFFSET 0x00110000u   /* VRAM-relative colour block */
#define GRB_ZB_OFFSET 0x00154000u   /* VRAM-relative depth block, directly after the colour block */
#define GRB_BLOCK_BYTES 0x00044000u /* 512 x 272 x 2 bytes */
#define GRB_SAVE_WORDS ((2u * GRB_BLOCK_BYTES) / 4u)
#define GRB_ROWS 272u
#define GRB_FILL 0x5a5a5a5au
#define GRB_GREEN 0xff00ff00u       /* the drawing sprites (ABGR): 5650 0x07e0 */
#define GRB_RED 0xff0000ffu         /* the depth-only clears (ABGR): 5650 0x001f */
#define GRB_ZCLEAR 0x4000u
#define GRB_ZSPRITE 0x0100u
#define GRB_LIST_WORDS 96u
#define GRB_VTX_WORDS 16u
#define GRB_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per list */
#define GRB_WAIT_POLL_US 100u
#define GRB_WAIT_DONE 0u        /* the draw record's word 4: how the wait ended */
#define GRB_WAIT_FREED 1u
#define GRB_WAIT_DEADLINE 2u
#define GRB_WAIT_REJECTED 3u
#define GRB_SKIP_WEDGED 0xffffffffu /* the SKIP result once a reset left the GE busy */

enum { GRB_K_COLOUR, GRB_K_ZBW, GRB_K_ZCLEAR };
enum { GRB_BUF_C, GRB_BUF_Z };

/* psm: 3 (8888) or 0 (5650); the scissor is x 0..sx1, y 0..271; the drawing sprite covers
   rows y0 .. y1 - 1 (x 0..511 for GRB_K_COLOUR, x 256..511 for GRB_K_ZBW). */
struct grb_cell {
    const char *name;
    uint8_t kind, psm;
    uint16_t fbw, zbw, sx1, y0, y1;
};

#define GRB_CELL_COUNT 5u
static const struct grb_cell grb_cells[GRB_CELL_COUNT] = {
    {"raster-512-x511", GRB_K_COLOUR, 3u, 512u, 512u, 511u, 0u, 16u},
    {"raster-500-x511", GRB_K_COLOUR, 3u, 500u, 512u, 511u, 0u, 16u},
    {"raster-256-x479", GRB_K_COLOUR, 3u, 256u, 512u, 479u, 100u, 110u},
    {"depth-zbw256-past", GRB_K_ZBW, 0u, 512u, 256u, 511u, 0u, 10u},
    {"depth-clear-scissor", GRB_K_ZCLEAR, 0u, 512u, 512u, 99u, 0u, 0u},
};
_Static_assert(sizeof(grb_cells) / sizeof(grb_cells[0]) == GRB_CELL_COUNT, "GRB_CELL_COUNT");

/* raw 0: a summary read; raw 1: the 16 pixels from (row0, col0). rows 0: the whole block. */
struct grb_read {
    uint8_t cell, raw, buf;
    const char *suffix;
    uint16_t row0, rows, col0, cols;
};

#define GRB_READ_COUNT 31u
static const struct grb_read grb_reads[GRB_READ_COUNT] = {
    {0u, 0u, GRB_BUF_C, "all", 0u, 0u, 0u, 0u},
    {0u, 0u, GRB_BUF_C, "c480", 0u, 16u, 480u, 32u},
    {0u, 0u, GRB_BUF_C, "row16", 16u, 1u, 0u, 512u},
    {0u, 1u, GRB_BUF_C, "r0-x496", 0u, 1u, 496u, 16u},
    {1u, 0u, GRB_BUF_C, "all", 0u, 0u, 0u, 0u},
    {1u, 0u, GRB_BUF_C, "r15-x488", 15u, 1u, 488u, 12u},
    {1u, 0u, GRB_BUF_C, "row16-x0", 16u, 1u, 0u, 12u},
    {1u, 0u, GRB_BUF_C, "row16-x12", 16u, 1u, 12u, 488u},
    {1u, 1u, GRB_BUF_C, "r16-x0", 16u, 1u, 0u, 16u},
    {2u, 0u, GRB_BUF_C, "all", 0u, 0u, 0u, 0u},
    {2u, 0u, GRB_BUF_C, "rows100to109", 100u, 10u, 0u, 256u},
    {2u, 0u, GRB_BUF_C, "row110-x0", 110u, 1u, 0u, 224u},
    {2u, 0u, GRB_BUF_C, "row110-x224", 110u, 1u, 224u, 32u},
    {2u, 0u, GRB_BUF_C, "row99", 99u, 1u, 0u, 256u},
    {2u, 0u, GRB_BUF_C, "row111", 111u, 1u, 0u, 256u},
    {2u, 1u, GRB_BUF_C, "r110-x216", 110u, 1u, 216u, 16u},
    {3u, 0u, GRB_BUF_Z, "z-all", 0u, 0u, 0u, 0u},
    {3u, 0u, GRB_BUF_Z, "z-row0", 0u, 1u, 0u, 256u},
    {3u, 0u, GRB_BUF_Z, "z-rows1to10", 1u, 10u, 0u, 256u},
    {3u, 0u, GRB_BUF_Z, "z-rows11to271", 11u, 261u, 0u, 256u},
    {3u, 0u, GRB_BUF_Z, "z-row272", 272u, 1u, 0u, 256u},
    {3u, 0u, GRB_BUF_C, "c-all", 0u, 0u, 0u, 0u},
    {3u, 0u, GRB_BUF_C, "c-sprite", 0u, 10u, 256u, 256u},
    {3u, 1u, GRB_BUF_Z, "z-r1-x0", 1u, 1u, 0u, 16u},
    {3u, 1u, GRB_BUF_Z, "z-r10-x240", 10u, 1u, 240u, 16u},
    {4u, 0u, GRB_BUF_Z, "z-all", 0u, 0u, 0u, 0u},
    {4u, 0u, GRB_BUF_Z, "z-in", 0u, 272u, 0u, 100u},
    {4u, 0u, GRB_BUF_Z, "z-out", 0u, 272u, 100u, 412u},
    {4u, 0u, GRB_BUF_C, "c-all", 0u, 0u, 0u, 0u},
    {4u, 1u, GRB_BUF_Z, "z-r0-x92", 0u, 1u, 92u, 16u},
    {4u, 1u, GRB_BUF_Z, "z-r271-x92", 271u, 1u, 92u, 16u},
};
_Static_assert(sizeof(grb_reads) / sizeof(grb_reads[0]) == GRB_READ_COUNT, "GRB_READ_COUNT");

static uint32_t s_grb_vtx[GRB_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_grb_list[GRB_LIST_WORDS] __attribute__((aligned(64)));
static PspGeContext s_grb_ctx __attribute__((aligned(64)));
static uint32_t s_grb_save[GRB_SAVE_WORDS];
static uint32_t s_grb_out[16];
static volatile uint32_t *s_grb_vram;   /* plain uncached mirror: the colour block, then depth */
static volatile uint16_t *s_grb_zview;  /* uncached 0x04200000 mirror of the depth block */

static uint32_t grb_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t grb_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The pixels buffer `buf` holds in cell c's format. */
static uint32_t grb_pixels(const struct grb_cell *c, uint32_t buf)
{
    return buf == GRB_BUF_C && c->psm == 3u ? GRB_BLOCK_BYTES / 4u : GRB_BLOCK_BYTES / 2u;
}

/* Pixel k (< grb_pixels) of buffer `buf`, zero-extended. */
static uint32_t grb_pixel(const struct grb_cell *c, uint32_t buf, uint32_t k)
{
    if (buf == GRB_BUF_Z) {
        return s_grb_zview[k];
    }
    if (c->psm == 3u) {
        return s_grb_vram[k];
    }
    return ((volatile uint16_t *)s_grb_vram)[k];
}

/* The drawn, cleared and fill values of buffer `buf` in cell c's format. */
static void grb_values(const struct grb_cell *c, uint32_t buf, uint32_t *v)
{
    if (buf == GRB_BUF_Z) {
        v[0] = GRB_ZSPRITE;
        v[1] = GRB_ZCLEAR;
        v[2] = GRB_FILL & 0xffffu;
    } else if (c->psm == 3u) {
        v[0] = GRB_GREEN;
        v[1] = GRB_RED;
        v[2] = GRB_FILL;
    } else {
        v[0] = 0x07e0u;
        v[1] = 0x001fu;
        v[2] = GRB_FILL & 0xffffu;
    }
}

/* One through-mode vertex: 8888 colour; float x, y, z (vertex type 0x80019c). */
static uint32_t grb_vtx(uint32_t *out, uint32_t col, float x, float y, float z)
{
    out[0] = col;
    out[1] = grb_fbits(x);
    out[2] = grb_fbits(y);
    out[3] = grb_fbits(z);
    return 4u;
}

/* The cell's vertices: the drawing sprite, or the 512x272 clear and the depth sprite. */
static void grb_vertices(const struct grb_cell *c)
{
    uint32_t n = 0;
    if (c->kind == GRB_K_COLOUR) {
        n += grb_vtx(s_grb_vtx + n, GRB_GREEN, 0.0f, (float)c->y0, 0.0f);
        n += grb_vtx(s_grb_vtx + n, GRB_GREEN, 512.0f, (float)c->y1, 0.0f);
    } else {
        n += grb_vtx(s_grb_vtx + n, GRB_RED, 0.0f, 0.0f, (float)GRB_ZCLEAR);
        n += grb_vtx(s_grb_vtx + n, GRB_RED, 512.0f, (float)GRB_ROWS, (float)GRB_ZCLEAR);
        n += grb_vtx(s_grb_vtx + n, GRB_GREEN, 256.0f, (float)c->y0, (float)GRB_ZSPRITE);
        n += grb_vtx(s_grb_vtx + n, GRB_GREEN, 512.0f, (float)c->y1, (float)GRB_ZSPRITE);
    }
}

/* The cell's display list; returns the word count. Every state the draws read is set. */
static uint32_t grb_list(const struct grb_cell *c, uint32_t vtx, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    uint32_t n = 0;
#define GRB_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GRB_W(0x10, (vtx >> 8) & 0x000f0000u);
    GRB_W(0x9c, GRB_FB_OFFSET);
    GRB_W(0x9d, c->fbw);
    GRB_W(0xd2, c->psm);
    GRB_W(0x9e, GRB_ZB_OFFSET);
    GRB_W(0x9f, c->zbw);
    GRB_W(0x15, 0);             /* drawing region x 0..511, y 0..271 */
    GRB_W(0x16, 511u | ((GRB_ROWS - 1u) << 10));
    GRB_W(0xd4, 0);             /* scissor x 0..sx1, y 0..271 */
    GRB_W(0xd5, (uint32_t)c->sx1 | ((GRB_ROWS - 1u) << 10));
    GRB_W(0x4c, 0);
    GRB_W(0x4d, 0);
    GRB_W(0xd6, 0);
    GRB_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GRB_W(off_units[i], 0); /* lighting, clipping, culling, fog, dither, blend, tests, logic */
    }
    GRB_W(0x1e, 0);             /* texture off */
    GRB_W(0x50, 0);             /* flat shading */
    GRB_W(0xd3, 0);             /* clear mode off */
    GRB_W(0xe7, 1);             /* depth writes off */
    GRB_W(0xe8, 0);
    GRB_W(0xe9, 0);
    GRB_W(0xdb, 0x00ff0001u);   /* alpha test ALWAYS */
    GRB_W(0xd8, 1);             /* colour test ALWAYS */
    GRB_W(0xd9, 0);
    GRB_W(0xda, 0);
    GRB_W(0xdc, 0x00ff0001u);   /* stencil test ALWAYS */
    GRB_W(0xdd, 0);             /* KEEP, KEEP, KEEP */
    GRB_W(0xde, 1);             /* depth test ALWAYS */
    GRB_W(0xdf, 0x32u);
    GRB_W(0xe0, 0);
    GRB_W(0xe1, 0);
    GRB_W(0xe6, 3);             /* logic op COPY */
    GRB_W(0xcf, 0);
    GRB_W(0xcd, 0);
    GRB_W(0xce, 0);
    GRB_W(0x53, 0);             /* MATERIALUPDATE: vertex colour is the only colour source */
    GRB_W(0x55, 0xffffffu);
    GRB_W(0x58, 0xffu);
    GRB_W(0x12, 0x0080019cu);   /* through, 8888 colour, float position */
    GRB_W(0x01, vtx);
    if (c->kind == GRB_K_COLOUR) {
        GRB_W(0x04, (6u << 16) | 2u);   /* the drawing sprite */
    } else {
        GRB_W(0xe7, 0);         /* depth writes on */
        GRB_W(0xd3, 0x401u);    /* clear mode, depth only */
        GRB_W(0x04, (6u << 16) | 2u);   /* the 512x272 clear at depth 0x4000 */
        GRB_W(0xd3, 0);
        if (c->kind == GRB_K_ZBW) {
            GRB_W(0x23, 1);     /* depth test on, ALWAYS, writes on */
            GRB_W(0x01, vtx + 2u * 16u);
            GRB_W(0x04, (6u << 16) | 2u);   /* the depth sprite at 0x0100 */
            GRB_W(0x23, 0);
        }
        GRB_W(0xe7, 1);
    }
    GRB_W(0x0f, 0);
    GRB_W(0x0c, 0);
#undef GRB_W
    return n;
}

/* One read of the cell's buffers, recorded as described at the top of the section. */
static void grb_read(const struct grb_cell *c, const struct grb_read *r)
{
    static char row[64];
    const uint32_t pixels = grb_pixels(c, r->buf);
    const uint32_t stride = r->buf == GRB_BUF_Z ? c->zbw : c->fbw;
    const uint32_t rows = r->rows == 0u ? 1u : r->rows;
    const uint32_t cols = r->rows == 0u ? pixels : r->cols;
    const uint32_t base = r->rows == 0u ? 0u : (uint32_t)r->row0 * stride + r->col0;
    const int fits = (r->rows == 0u || (uint32_t)r->col0 + r->cols <= stride) &&
                     (!r->raw || cols == 16u) && cols != 0u &&
                     base + (rows - 1u) * stride + cols <= pixels;
    snprintf(row, sizeof(row), "%s-%s", c->name, r->suffix);
    memset(s_grb_out, 0, sizeof(s_grb_out));
    if (!fits) {
        hle_record(row, "FAIL", 1u, s_grb_out, r->raw ? 16u : 8u);
        return;
    }
    if (r->raw) {
        for (uint32_t x = 0; x < 16u; x++) {
            s_grb_out[x] = grb_pixel(c, r->buf, base + x);
        }
        hle_record(row, "PASS", 0, s_grb_out, 16u);
        return;
    }
    uint32_t v[3];
    grb_values(c, r->buf, v);
    /* 8888 colour: RGB only (the alpha byte is the stencil byte the draws leave as filled). */
    const uint32_t m = r->buf == GRB_BUF_C && c->psm == 3u ? 0x00ffffffu : 0xffffffffu;
    uint32_t count[4] = {0u, 0u, 0u, 0u};
    uint32_t first_other = 0u;
    uint32_t first_index = 0xffffffffu;
    for (uint32_t y = 0; y < rows; y++) {
        for (uint32_t x = 0; x < cols; x++) {
            const uint32_t p = grb_pixel(c, r->buf, base + y * stride + x);
            const uint32_t q = p & m;
            const uint32_t k = q == (v[0] & m)   ? 0u
                               : q == (v[1] & m) ? 1u
                               : q == (v[2] & m) ? 2u
                                                 : 3u;
            if (k == 3u && count[3] == 0u) {
                first_other = p;
                first_index = y * cols + x;
            }
            count[k]++;
        }
    }
    s_grb_out[0] = rows * cols;
    s_grb_out[1] = count[0];
    s_grb_out[2] = count[1];
    s_grb_out[3] = count[2];
    s_grb_out[4] = count[3];
    s_grb_out[5] = first_other;
    s_grb_out[6] = first_index;
    s_grb_out[7] = grb_pixel(c, r->buf, base);
    hle_record(row, "PASS", 0, s_grb_out, 8u);
}

/* Wait (bounded) for the probe's own list `qid`: GRB_WAIT_DONE when its peek reads
   PSP_GE_LIST_DONE, GRB_WAIT_FREED when it reads 0x80000100 (the slot was freed after the list
   ended: PSP-GE-SYNC-001 saw a completed list peek that within 1 ms when another GE client synced;
   only the list's end or a break frees it, and the probe breaks only after the deadline),
   GRB_WAIT_DEADLINE when neither by the deadline, GRB_WAIT_REJECTED when the enqueue failed. The
   last peek is left in s_grb_list_state. Other clients' lists (the VSH's) do not decide it. */
static int s_grb_list_state;

static uint32_t grb_wait(int qid)
{
    s_grb_list_state = qid;
    if (qid < 0) {
        return GRB_WAIT_REJECTED;
    }
    for (unsigned i = 0; i < GRB_WAIT_POLLS; i++) {
        s_grb_list_state = sceGeListSync(qid, 1);
        if (s_grb_list_state == PSP_GE_LIST_DONE) {
            return GRB_WAIT_DONE;
        }
        if ((uint32_t)s_grb_list_state == 0x80000100u) {
            return GRB_WAIT_FREED;
        }
        sceKernelDelayThread(GRB_WAIT_POLL_US);
    }
    return GRB_WAIT_DEADLINE;
}

/* One cell: fill both blocks, build the list, queue it with the GE context, wait (bounded),
   then the `-draw` record and the cell's reads. */
static int grb_draw(uint32_t index)
{
    static char row[64];
    const struct grb_cell *c = &grb_cells[index];
    hle_step(c->name);
    for (uint32_t i = 0; i < GRB_SAVE_WORDS; i++) {
        s_grb_vram[i] = GRB_FILL;
    }
    __asm__ volatile("sync" ::: "memory");
    grb_vertices(c);
    const uint32_t words = grb_list(c, grb_phys(s_grb_vtx), s_grb_list);
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_grb_ctx;
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_grb_list, NULL, -1, &args);
    const uint32_t wait = grb_wait(qid);
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    const int list_state = s_grb_list_state;
    int draw_state = sceGeDrawSync(1); /* the whole GE, for the record only */
    int reset_rc = 0;
    int wedged = 0;
    if (wait == GRB_WAIT_DEADLINE) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        /* Word 2 becomes the whole GE's state after the reset's bounded idle wait. */
        for (unsigned i = 0; i < GRB_WAIT_POLLS; i++) {
            draw_state = sceGeDrawSync(1);
            if (draw_state == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GRB_WAIT_POLL_US);
        }
        wedged = draw_state != PSP_GE_LIST_DONE;
    }
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, wait, (uint32_t)reset_rc, words, c->fbw, c->zbw};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    const char *status = wait == GRB_WAIT_REJECTED ? "FAIL"
                         : wait == GRB_WAIT_DEADLINE ? "TIMEOUT" : "PASS";
    hle_record(row, status, (uint32_t)qid, draw, 9);
    for (uint32_t i = 0; i < GRB_READ_COUNT; i++) {
        if (grb_reads[i].cell == index) {
            grb_read(c, &grb_reads[i]);
        }
    }
    return wedged;
}

/* Every record after `display-check` as SKIP, with its usual word count and `address` as its
   result; nothing touches VRAM or the GE. */
/* Cells first.. as SKIP records with their usual word counts (all 0) and `address` as the result. */
static void grb_skip_from(uint32_t first, uint32_t address)
{
    static char row[64];
    memset(s_grb_out, 0, sizeof(s_grb_out));
    for (uint32_t c = 0; c < GRB_CELL_COUNT; c++) {
        if (c < first) {
            continue;
        }
        snprintf(row, sizeof(row), "%s-draw", grb_cells[c].name);
        hle_record(row, "SKIP", address, s_grb_out, 9);
        for (uint32_t i = 0; i < GRB_READ_COUNT; i++) {
            if (grb_reads[i].cell == c) {
                snprintf(row, sizeof(row), "%s-%s", grb_cells[c].name, grb_reads[i].suffix);
                hle_record(row, "SKIP", address, s_grb_out, grb_reads[i].raw ? 16u : 8u);
            }
        }
    }
}

static void grb_skip_all(uint32_t address)
{
    grb_skip_from(0u, address);
    hle_record("vram-restore", "SKIP", address, s_grb_out, 2);
}

static int hle_run(void)
{
    hle_step("display-check");
    void *top = NULL;
    int width = 0;
    int format = -1;
    const int fb_rc = sceDisplayGetFrameBuf(&top, &width, &format, PSP_DISPLAY_SETBUF_IMMEDIATE);
    const uint32_t address = (uint32_t)(uintptr_t)top;
    const int known = fb_rc >= 0 && top != NULL && width > 0 && width <= 4096 && format >= 0 &&
                      format <= 3;
    const uint32_t span = known ? (uint32_t)width * GRB_ROWS * (format == 3 ? 4u : 2u) : 0u;
    const int in_vram = (address & 0x0f800000u) == 0x04000000u;
    const uint32_t offset = address & 0x001fffffu;
    /* Diagnostic only: whether a scanned-out display would overlap the block. */
    const int overlap = known && in_vram && offset < GRB_FB_OFFSET + 2u * GRB_BLOCK_BYTES &&
                        offset + span > GRB_FB_OFFSET;
    /* #3343: draw only when no framebuffer is scanned out (result >= 0, null address); any
       scanout (the XMB keeps live data in 0x110000..0x13ffff) or an unreadable display refuses. */
    const int refuse = !(fb_rc >= 0 && top == NULL);
    int ge_idle = 0;
    uint32_t idle_polls = 0u;
    for (unsigned i = 0; !refuse && i < GRB_WAIT_POLLS; i++) {
        if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
            ge_idle = 1;
            break;
        }
        idle_polls++;
        sceKernelDelayThread(GRB_WAIT_POLL_US);
    }
    const uint32_t check[9] = {(uint32_t)fb_rc, address, (uint32_t)width, (uint32_t)format,
                               offset, span, (uint32_t)(refuse | (overlap << 1)), (uint32_t)ge_idle,
                               idle_polls};
    hle_record("display-check", refuse || !ge_idle ? "SKIP" : "PASS", address, check, 9);
    if (refuse || !ge_idle) {
        grb_skip_all(address);
        return 1;
    }
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    s_grb_vram = (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GRB_FB_OFFSET);
    s_grb_zview = (volatile uint16_t *)(uintptr_t)((vram | 0x40200000u) + GRB_ZB_OFFSET);
    hle_step("vram-save");
    for (uint32_t i = 0; i < GRB_SAVE_WORDS; i++) {
        s_grb_save[i] = s_grb_vram[i];
    }
    for (uint32_t i = 0; i < GRB_CELL_COUNT; i++) {
        if (grb_draw(i)) {
            /* The GE stayed busy after the reset: queue nothing more; the block is still restored. */
            grb_skip_from(i + 1u, GRB_SKIP_WEDGED);
            break;
        }
    }
    hle_step("vram-restore");
    for (uint32_t i = 0; i < GRB_SAVE_WORDS; i++) {
        s_grb_vram[i] = s_grb_save[i];
    }
    __asm__ volatile("sync" ::: "memory");
    uint32_t mismatches = 0u;
    for (uint32_t i = 0; i < GRB_SAVE_WORDS; i++) {
        mismatches += s_grb_vram[i] != s_grb_save[i];
    }
    const uint32_t restore[2] = {GRB_SAVE_WORDS, mismatches};
    hle_record("vram-restore", mismatches == 0u ? "PASS" : "FAIL", 0, restore, 2);
    return 1;
}

#endif /* GE_CASE_RASTER_BOUNDS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_DEPTH_BOUNDS

#include <pspdisplay.h>

/* ==== GE depth bounds cells (PSP-GE-RASTER-004, #2193) ====
 * ge-raster-bounds' depth questions again, with a readout that does not depend on a depth view.
 * That case read depth through the uncached 0x04200000 mirror, and in the XMB context the mirror
 * read 0 for every word, the probe's own fill included (PSP-3000, 2026-11-13, boot 214), so its
 * depth cells decided nothing. Here every depth answer is read as COLOUR: after a cell's depth
 * writes, depth-tested sprites (EQUAL, depth writes off) each paint one colour where the stored
 * depth equals one value, as ge-depth-round reads depth. A pixel's colour then names the depth
 * the GE's own test read there:
 *
 *   blue   0xf800  depth 0x0100 (the tag value)
 *   yellow 0x07ff  depth 0x4000 (the 512x272 depth-only clear)
 *   red    0x001f  depth 0x7000 (dr-zbw256's background) or, in dc-scissor, 0x5a5a (the CPU fill)
 *   white  0xffff  the EQUAL test passed against 0x1234, a value nothing wrote: the test did
 *                  not compare
 *   green  0x07e0  the colour of dw-test-zbw256's and ctl-zbw512's tag draws, not painted over;
 *                  in dr-zbw256, the colour of a first readout sprite drawn with the test on and
 *                  ALWAYS, so green there is a pixel the GE draws whose depth equals none of the
 *                  values
 *   fill   0x5a5a  nothing drew here
 *
 * Each cell is one display list of project-written command words (no game data): through mode,
 * float positions, 8888 vertex colour, no texture, a 5650 colour buffer at fbw 512, the drawing
 * region and scissor x 0..511, y 0..271 unless the cell says otherwise, and ge-raster-bounds'
 * base state. A "tag" is a 16x1 sprite; tag y lies on row y at group y (a group is 16 columns),
 * so the row and the group where a tag shows give the address the GE used.
 *
 *   ctl-zbw512       zbw 512 (control, every column inside the depth buffer). A depth-only clear
 *                    of 512x272 to 0x4000; tags y 0..14 at x 256 + 16y, depth 0x0100, drawn with
 *                    the depth test on (ALWAYS) and depth writes on; readout over x 0..511,
 *                    rows 0..15. Expected whatever the bounds rule: row y of the past half
 *                    (x 256..511) blue at group y, yellow elsewhere.
 *   dw-test-zbw256   zbw 256. The same clear and the same tags, now at columns past zbw; readout
 *                    over x 0..255 only (columns the depth test reads without doubt). Blue at
 *                    row y + 1, group y: the write ran on linearly into the next row. Blue at
 *                    row y, group y: it wrapped within the row. No blue in rows 0..15: no tag
 *                    depth landed in those rows (dropped, or written somewhere else; the -zp
 *                    count of 0x0100 words tells the two apart only if the plain mirror reads
 *                    depth). The past half's green count shows the tags' colour was drawn.
 *   dw-clear-zbw256  the same with the tags written by clear-mode depth-only sprites.
 *   dr-zbw256        zbw 256. The clear; then, inside the buffer, a clear-mode background of
 *                    0x7000 over x 0..255, rows 0..16 and tags y 0..15 at x 16y (depth 0x0100);
 *                    readout over x 0..511, rows 0..15, after a green sprite over the same
 *                    pixels with the test on and ALWAYS. The in half (x 0..255) shows the tags
 *                    where they were written. In the past half, row y blue at group y + 1 (row 15
 *                    all red): the depth test read on linearly, the next row's depth. Blue at
 *                    group y: it read its own row. White: it did not compare. Green: it compared
 *                    and the depth it read equals none of the three values. Fill: the GE drew
 *                    nothing there even under ALWAYS.
 *   dc-scissor       zbw 512. Under scissor x 0..99, a depth-only clear of 512x272 to 0x4000;
 *                    then under scissor x 0..511 a readout over 512x272: yellow where depth is
 *                    0x4000, red where it still equals the CPU fill 0x5a5a. Red at x 100..511:
 *                    the clear honoured the scissor.
 * These lines are a reading key, not a prediction of the PSP's result.
 *
 * Layout, display check, save and restore are ge-raster-bounds': a 0x44000-byte colour block at
 * VRAM 0x110000 and a 0x44000-byte depth block at 0x154000, saved before the first cell and
 * written back after the last; before every cell the CPU fills both with 0x5a5a5a5a through the
 * plain uncached mirror. Every write the lists can make stays inside the 0x88000 bytes: colour
 * at fbw 512 and 2 bytes a pixel ends at row 271; depth index y * zbw + x is at most
 * 271 * 512 + 511, and the 0x2040 XOR of PSP-VRAM-MIRROR-001 maps the depth block onto itself.
 * The probe changes no GE setting outside its lists (it reads the eDRAM size and address only).
 *
 * Records: `display-check` (as ge-raster-bounds'), `edram` (2 words: sceGeEdramGetSize and
 * sceGeEdramGetAddr), then per cell `<cell>-draw` (9 words: qid, the probe's own list's last
 * peek, the whole GE's sceGeDrawSync(1), elapsed us, how the wait ended, the sceGeBreak(1)
 * result, the list length in words, zbw, the vertices used; FAIL when the list or vertex buffer
 * would overflow or the enqueue was refused, and then nothing was queued). For the four tag
 * cells, per half (`in` x 0..255, `past` x 256..511) over rows 0..15: `-blue`, `-yellow`, `-red`
 * (16 words: word y's bit g is set when all 16 pixels of group g on row y are that colour),
 * `-rest` (the groups that are none of the three throughout) and `-sum` (9 words: the pixel
 * count; the blue, yellow, red, white, green, fill and other counts; the first other pixel).
 * For dc-scissor: `-in-sum` (x 0..99) and `-out-sum` (x 100..511) over all 272 rows, and two
 * raw rows of 16 pixels from x 92 on rows 0 and 271. Then for every cell two position-free
 * counts over the whole depth block, `-zp` through the plain uncached mirror and `-zv` through
 * the uncached 0x04200000 mirror (8 words: the 16-bit words equal to 0x0100, 0x4000, 0x7000, the
 * fill and anything else; the first other word and its index; the block's first word), and for
 * ctl-zbw512 `-zx` (3 words: how many of the 240 tag pixels read 0x0100 through the plain mirror
 * at the depth index XOR 0x1020, that is byte offset XOR 0x2040, how many at the plain index,
 * and 240). The colour records decide the cells; -zp, -zv, -zx and `edram` only describe how
 * depth can be read in this context. After the last cell, `vram-restore` (2 words). */

#define GDB_FB_OFFSET 0x00110000u   /* VRAM-relative colour block (ge-raster-bounds' block) */
#define GDB_ZB_OFFSET 0x00154000u   /* VRAM-relative depth block, directly after it */
#define GDB_BLOCK_BYTES 0x00044000u /* 512 x 272 x 2 bytes */
#define GDB_SAVE_WORDS ((2u * GDB_BLOCK_BYTES) / 4u)
#define GDB_DEPTH_WORDS (GDB_BLOCK_BYTES / 2u)
#define GDB_ROWS 272u
#define GDB_FBW 512u
#define GDB_FILL 0x5a5a5a5au
#define GDB_FILL16 0x5a5au
#define GDB_BLUE 0xffff0000u        /* vertex colours (ABGR) and their 5650 pixels */
#define GDB_BLUE16 0xf800u
#define GDB_YELLOW 0xff00ffffu
#define GDB_YELLOW16 0x07ffu
#define GDB_RED 0xff0000ffu
#define GDB_RED16 0x001fu
#define GDB_WHITE 0xffffffffu
#define GDB_WHITE16 0xffffu
#define GDB_GREEN 0xff00ff00u
#define GDB_GREEN16 0x07e0u
#define GDB_Z_TAG 0x0100u
#define GDB_Z_CLEAR 0x4000u
#define GDB_Z_HIGH 0x7000u
#define GDB_Z_NONE 0x1234u          /* written by nothing: an EQUAL pass against it is no compare */
#define GDB_TAG_COLS 16u
#define GDB_READ_ROWS 16u
#define GDB_HALF_COLS 256u
#define GDB_WTAGS 15u               /* tags y 0..14 of the write cells: row y + 1 stays a read row */
#define GDB_RTAGS 16u               /* tags y 0..15 of dr-zbw256 */
#define GDB_LIST_WORDS 192u
#define GDB_VTX_MAX 64u             /* vertices; 4 words each */
#define GDB_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per list */
#define GDB_WAIT_POLL_US 100u
#define GDB_WAIT_DONE 0u
#define GDB_WAIT_FREED 1u
#define GDB_WAIT_DEADLINE 2u
#define GDB_WAIT_REJECTED 3u
#define GDB_WAIT_UNBUILT 4u         /* the list or vertex buffer would overflow: nothing queued */
#define GDB_SKIP_WEDGED 0xffffffffu

enum { GDB_K_CTL, GDB_K_WTEST, GDB_K_WCLEAR, GDB_K_READ, GDB_K_SCISSOR };

struct gdb_cell {
    const char *name;
    uint8_t kind;
    uint16_t zbw;
};
#define GDB_CELL_COUNT 5u
static const struct gdb_cell gdb_cells[GDB_CELL_COUNT] = {
    {"ctl-zbw512", GDB_K_CTL, 512u},
    {"dw-test-zbw256", GDB_K_WTEST, 256u},
    {"dw-clear-zbw256", GDB_K_WCLEAR, 256u},
    {"dr-zbw256", GDB_K_READ, 256u},
    {"dc-scissor", GDB_K_SCISSOR, 512u},
};
_Static_assert(sizeof(gdb_cells) / sizeof(gdb_cells[0]) == GDB_CELL_COUNT, "GDB_CELL_COUNT");

static uint32_t s_gdb_vtx[GDB_VTX_MAX * 4u] __attribute__((aligned(64)));
static uint32_t s_gdb_list[GDB_LIST_WORDS] __attribute__((aligned(64)));
static PspGeContext s_gdb_ctx __attribute__((aligned(64)));
static uint32_t s_gdb_save[GDB_SAVE_WORDS];
static uint32_t s_gdb_out[16];
static volatile uint32_t *s_gdb_vram;    /* plain uncached mirror: the colour block, then depth */
static volatile uint16_t *s_gdb_zplain;  /* plain uncached mirror of the depth block */
static volatile uint16_t *s_gdb_zview;   /* uncached 0x04200000 mirror of the depth block */
static uint32_t s_gdb_vtx_phys;
static uint32_t s_gdb_n;                 /* list words built */
static uint32_t s_gdb_nv;                /* vertices built */
static int s_gdb_overflow;
static int s_gdb_skip;                   /* records are SKIP with s_gdb_skip_result; no VRAM read */
static uint32_t s_gdb_skip_result;

static uint32_t gdb_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void gdb_w(uint32_t cmd, uint32_t data)
{
    if (s_gdb_n >= GDB_LIST_WORDS) {
        s_gdb_overflow = 1;
        return;
    }
    s_gdb_list[s_gdb_n++] = (cmd << 24) | (data & 0x00ffffffu);
}

/* One through-mode sprite x0..x1-1, y0..y1-1 at depth z (vertex type 0x80019c): two vertices and
   the VADDR and PRIM words that draw them. */
static void gdb_sprite(uint32_t col, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                       uint32_t z)
{
    if (s_gdb_nv + 2u > GDB_VTX_MAX) {
        s_gdb_overflow = 1;
        return;
    }
    uint32_t *v = s_gdb_vtx + s_gdb_nv * 4u;
    v[0] = col;
    v[1] = gdb_fbits((float)x0);
    v[2] = gdb_fbits((float)y0);
    v[3] = gdb_fbits((float)z);
    v[4] = col;
    v[5] = gdb_fbits((float)x1);
    v[6] = gdb_fbits((float)y1);
    v[7] = gdb_fbits((float)z);
    gdb_w(0x01, s_gdb_vtx_phys + s_gdb_nv * 16u);
    gdb_w(0x04, (6u << 16) | 2u);
    s_gdb_nv += 2u;
}

/* The readout: with the depth test on (EQUAL) and depth writes off, one sprite per value over
   x 0..x1-1, rows 0..rows-1; white last. `red_z` is the depth red stands for. With `base`, a
   green sprite is drawn first with the test on and ALWAYS. */
static void gdb_readout(uint32_t x1, uint32_t rows, uint32_t red_z, int with_blue, int base)
{
    gdb_w(0xe7, 1);             /* depth writes off */
    gdb_w(0x23, 1);             /* depth test on */
    if (base) {
        gdb_w(0xde, 1);         /* depth test ALWAYS */
        gdb_sprite(GDB_GREEN, 0u, 0u, x1, rows, GDB_Z_NONE);
    }
    gdb_w(0xde, 2);             /* depth test EQUAL */
    if (with_blue) {
        gdb_sprite(GDB_BLUE, 0u, 0u, x1, rows, GDB_Z_TAG);
    }
    gdb_sprite(GDB_YELLOW, 0u, 0u, x1, rows, GDB_Z_CLEAR);
    gdb_sprite(GDB_RED, 0u, 0u, x1, rows, red_z);
    gdb_sprite(GDB_WHITE, 0u, 0u, x1, rows, GDB_Z_NONE);
    gdb_w(0x23, 0);
    gdb_w(0xde, 1);
}

/* The cell's vertices and display list. Every state the draws read is set. */
static void gdb_build(const struct gdb_cell *c)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    s_gdb_n = 0u;
    s_gdb_nv = 0u;
    s_gdb_overflow = 0;
    /* One BASE word serves every VADDR: the vertex buffer must not cross a 16 MiB boundary. */
    if (((s_gdb_vtx_phys ^ (s_gdb_vtx_phys + GDB_VTX_MAX * 16u)) & 0xff000000u) != 0u) {
        s_gdb_overflow = 1;
        return;
    }
    gdb_w(0x10, (s_gdb_vtx_phys >> 8) & 0x000f0000u);
    gdb_w(0x9c, GDB_FB_OFFSET);
    gdb_w(0x9d, GDB_FBW);
    gdb_w(0xd2, 0);             /* 5650 */
    gdb_w(0x9e, GDB_ZB_OFFSET);
    gdb_w(0x9f, c->zbw);
    gdb_w(0x15, 0);             /* drawing region x 0..511, y 0..271 */
    gdb_w(0x16, 511u | ((GDB_ROWS - 1u) << 10));
    gdb_w(0xd4, 0);             /* scissor x 0..511 (0..99 for dc-scissor's clear), y 0..271 */
    gdb_w(0xd5, (c->kind == GDB_K_SCISSOR ? 99u : 511u) | ((GDB_ROWS - 1u) << 10));
    gdb_w(0x4c, 0);
    gdb_w(0x4d, 0);
    gdb_w(0xd6, 0);
    gdb_w(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        gdb_w(off_units[i], 0); /* lighting, clipping, culling, fog, dither, blend, tests, logic */
    }
    gdb_w(0x1e, 0);             /* texture off */
    gdb_w(0x50, 0);             /* flat shading */
    gdb_w(0xd3, 0);             /* clear mode off */
    gdb_w(0xe7, 1);             /* depth writes off */
    gdb_w(0xe8, 0);
    gdb_w(0xe9, 0);
    gdb_w(0xdb, 0x00ff0001u);   /* alpha test ALWAYS */
    gdb_w(0xd8, 1);             /* colour test ALWAYS */
    gdb_w(0xd9, 0);
    gdb_w(0xda, 0);
    gdb_w(0xdc, 0x00ff0001u);   /* stencil test ALWAYS */
    gdb_w(0xdd, 0);             /* KEEP, KEEP, KEEP */
    gdb_w(0xde, 1);             /* depth test ALWAYS */
    gdb_w(0xdf, 0x32u);
    gdb_w(0xe0, 0);
    gdb_w(0xe1, 0);
    gdb_w(0xe6, 3);             /* logic op COPY */
    gdb_w(0xcf, 0);
    gdb_w(0xcd, 0);
    gdb_w(0xce, 0);
    gdb_w(0x53, 0);             /* MATERIALUPDATE: vertex colour is the only colour source */
    gdb_w(0x55, 0xffffffu);
    gdb_w(0x58, 0xffu);
    gdb_w(0x12, 0x0080019cu);   /* through, 8888 colour, float position */

    gdb_w(0xe7, 0);             /* depth writes on */
    gdb_w(0xd3, 0x401u);        /* clear mode, depth only */
    gdb_sprite(GDB_RED, 0u, 0u, 512u, GDB_ROWS, GDB_Z_CLEAR);   /* the 512x272 clear */
    if (c->kind == GDB_K_WCLEAR) {
        for (uint32_t y = 0; y < GDB_WTAGS; y++) {
            const uint32_t x = GDB_HALF_COLS + GDB_TAG_COLS * y;
            gdb_sprite(GDB_GREEN, x, y, x + GDB_TAG_COLS, y + 1u, GDB_Z_TAG);
        }
    }
    if (c->kind == GDB_K_READ) {
        gdb_sprite(GDB_RED, 0u, 0u, GDB_HALF_COLS, GDB_READ_ROWS + 1u, GDB_Z_HIGH);
        for (uint32_t y = 0; y < GDB_RTAGS; y++) {
            const uint32_t x = GDB_TAG_COLS * y;
            gdb_sprite(GDB_GREEN, x, y, x + GDB_TAG_COLS, y + 1u, GDB_Z_TAG);
        }
    }
    gdb_w(0xd3, 0);             /* clear mode off */
    if (c->kind == GDB_K_CTL || c->kind == GDB_K_WTEST) {
        gdb_w(0x23, 1);         /* depth test on, ALWAYS, writes on: the tags */
        for (uint32_t y = 0; y < GDB_WTAGS; y++) {
            const uint32_t x = GDB_HALF_COLS + GDB_TAG_COLS * y;
            gdb_sprite(GDB_GREEN, x, y, x + GDB_TAG_COLS, y + 1u, GDB_Z_TAG);
        }
        gdb_w(0x23, 0);
    }
    switch (c->kind) {
    case GDB_K_CTL:
        gdb_readout(512u, GDB_READ_ROWS, GDB_Z_HIGH, 1, 0);
        break;
    case GDB_K_READ:
        gdb_readout(512u, GDB_READ_ROWS, GDB_Z_HIGH, 1, 1);
        break;
    case GDB_K_WTEST:
    case GDB_K_WCLEAR:
        gdb_readout(GDB_HALF_COLS, GDB_READ_ROWS, GDB_Z_HIGH, 1, 0);
        break;
    default:
        gdb_w(0xd5, 511u | ((GDB_ROWS - 1u) << 10));   /* scissor x 0..511 for the readout */
        gdb_readout(512u, GDB_ROWS, GDB_FILL16, 0, 0);
        break;
    }
    gdb_w(0xe7, 1);
    gdb_w(0x0f, 0);
    gdb_w(0x0c, 0);
}

/* One record of cell c: PASS with s_gdb_out, or SKIP with zeros when the cell did not run. */
static void gdb_emit(const struct gdb_cell *c, const char *part, const char *suffix,
                     uint32_t count)
{
    static char row[64];
    snprintf(row, sizeof(row), "%s-%s%s", c->name, part, suffix);
    if (s_gdb_skip) {
        memset(s_gdb_out, 0, sizeof(s_gdb_out));
        hle_record(row, "SKIP", s_gdb_skip_result, s_gdb_out, count);
    } else {
        hle_record(row, "PASS", 0, s_gdb_out, count);
    }
}

/* Colour pixel (x, y) of the 5650 block, and its class: 0 blue, 1 yellow, 2 red, 3 white,
   4 green, 5 fill, 6 other. */
static uint32_t gdb_colour(uint32_t x, uint32_t y)
{
    return ((volatile uint16_t *)s_gdb_vram)[y * GDB_FBW + x];
}

static uint32_t gdb_class(uint32_t p)
{
    return p == GDB_BLUE16     ? 0u
           : p == GDB_YELLOW16 ? 1u
           : p == GDB_RED16    ? 2u
           : p == GDB_WHITE16  ? 3u
           : p == GDB_GREEN16  ? 4u
           : p == GDB_FILL16   ? 5u
                               : 6u;
}

/* The `-sum` record of columns x0..x0+cols-1, rows 0..rows-1. */
static void gdb_sum(const struct gdb_cell *c, const char *part, uint32_t x0, uint32_t cols,
                    uint32_t rows)
{
    memset(s_gdb_out, 0, sizeof(s_gdb_out));
    if (!s_gdb_skip) {
        int seen_other = 0;
        for (uint32_t y = 0; y < rows; y++) {
            for (uint32_t x = 0; x < cols; x++) {
                const uint32_t p = gdb_colour(x0 + x, y);
                const uint32_t k = gdb_class(p);
                s_gdb_out[1u + k]++;
                if (k == 6u && !seen_other) {
                    seen_other = 1;
                    s_gdb_out[8] = p;
                }
            }
        }
        s_gdb_out[0] = rows * cols;
    }
    gdb_emit(c, part, "-sum", 9u);
}

/* The four mask records and the sum of one half (x0 = 0 or 256) over rows 0..15. */
static void gdb_half(const struct gdb_cell *c, const char *part, uint32_t x0)
{
    static const char *const suffix[4] = {"-blue", "-yellow", "-red", "-rest"};
    static uint32_t mask[4][GDB_READ_ROWS];
    memset(mask, 0, sizeof(mask));
    if (!s_gdb_skip) {
        for (uint32_t y = 0; y < GDB_READ_ROWS; y++) {
            for (uint32_t g = 0; g < GDB_HALF_COLS / GDB_TAG_COLS; g++) {
                const uint32_t first = gdb_class(gdb_colour(x0 + g * GDB_TAG_COLS, y));
                int uniform = first < 3u;
                for (uint32_t i = 1; uniform && i < GDB_TAG_COLS; i++) {
                    uniform = gdb_class(gdb_colour(x0 + g * GDB_TAG_COLS + i, y)) == first;
                }
                mask[uniform ? first : 3u][y] |= 1u << g;
            }
        }
    }
    for (uint32_t m = 0; m < 4u; m++) {
        memcpy(s_gdb_out, mask[m], sizeof(mask[m]));
        gdb_emit(c, part, suffix[m], GDB_READ_ROWS);
    }
    gdb_sum(c, part, x0, GDB_HALF_COLS, GDB_READ_ROWS);
}

/* 16 raw colour pixels from (x0, y). */
static void gdb_raw(const struct gdb_cell *c, const char *part, uint32_t x0, uint32_t y)
{
    memset(s_gdb_out, 0, sizeof(s_gdb_out));
    for (uint32_t i = 0; !s_gdb_skip && i < 16u; i++) {
        s_gdb_out[i] = gdb_colour(x0 + i, y);
    }
    gdb_emit(c, part, "", 16u);
}

/* A position-free count of the depth block's 16-bit words through mirror `z`. */
static void gdb_zcount(const struct gdb_cell *c, const char *part, volatile uint16_t *z)
{
    memset(s_gdb_out, 0, sizeof(s_gdb_out));
    if (!s_gdb_skip) {
        s_gdb_out[6] = 0xffffffffu;
        for (uint32_t k = 0; k < GDB_DEPTH_WORDS; k++) {
            const uint32_t p = z[k];
            const uint32_t j = p == GDB_Z_TAG     ? 0u
                               : p == GDB_Z_CLEAR ? 1u
                               : p == GDB_Z_HIGH  ? 2u
                               : p == GDB_FILL16  ? 3u
                                                  : 4u;
            if (j == 4u && s_gdb_out[4] == 0u) {
                s_gdb_out[5] = p;
                s_gdb_out[6] = k;
            }
            s_gdb_out[j]++;
        }
        s_gdb_out[7] = z[0];
    }
    gdb_emit(c, part, "", 8u);
}

/* ctl-zbw512's `-zx`: the tag pixels' depth words through the plain mirror, at the depth index
   XOR 0x1020 and at the plain index. */
static void gdb_zxor(const struct gdb_cell *c)
{
    memset(s_gdb_out, 0, sizeof(s_gdb_out));
    if (!s_gdb_skip) {
        for (uint32_t y = 0; y < GDB_WTAGS; y++) {
            for (uint32_t i = 0; i < GDB_TAG_COLS; i++) {
                const uint32_t k = y * 512u + GDB_HALF_COLS + GDB_TAG_COLS * y + i;
                s_gdb_out[0] += s_gdb_zplain[k ^ 0x1020u] == GDB_Z_TAG;
                s_gdb_out[1] += s_gdb_zplain[k] == GDB_Z_TAG;
            }
        }
        s_gdb_out[2] = GDB_WTAGS * GDB_TAG_COLS;
    }
    gdb_emit(c, "zx", "", 3u);
}

/* Every record of cell c after its `-draw` record, in order. */
static void gdb_reads(const struct gdb_cell *c)
{
    if (c->kind == GDB_K_SCISSOR) {
        gdb_sum(c, "in", 0u, 100u, GDB_ROWS);
        gdb_sum(c, "out", 100u, 412u, GDB_ROWS);
        gdb_raw(c, "r0-x92", 92u, 0u);
        gdb_raw(c, "r271-x92", 92u, GDB_ROWS - 1u);
    } else {
        gdb_half(c, "in", 0u);
        gdb_half(c, "past", GDB_HALF_COLS);
    }
    gdb_zcount(c, "zp", s_gdb_zplain);
    gdb_zcount(c, "zv", s_gdb_zview);
    if (c->kind == GDB_K_CTL) {
        gdb_zxor(c);
    }
}

/* Wait (bounded) for the probe's own list `qid`, as ge-raster-bounds' grb_wait does. */
static int s_gdb_list_state;

static uint32_t gdb_wait(int qid)
{
    s_gdb_list_state = qid;
    if (qid < 0) {
        return GDB_WAIT_REJECTED;
    }
    for (unsigned i = 0; i < GDB_WAIT_POLLS; i++) {
        s_gdb_list_state = sceGeListSync(qid, 1);
        if (s_gdb_list_state == PSP_GE_LIST_DONE) {
            return GDB_WAIT_DONE;
        }
        if ((uint32_t)s_gdb_list_state == 0x80000100u) {
            return GDB_WAIT_FREED;
        }
        sceKernelDelayThread(GDB_WAIT_POLL_US);
    }
    return GDB_WAIT_DEADLINE;
}

/* One cell: fill both blocks, build the list, queue it with the GE context, wait (bounded),
   then the `-draw` record and the cell's reads. Returns 1 when a reset left the GE busy. */
static int gdb_draw(uint32_t index)
{
    static char row[64];
    const struct gdb_cell *c = &gdb_cells[index];
    hle_step(c->name);
    for (uint32_t i = 0; i < GDB_SAVE_WORDS; i++) {
        s_gdb_vram[i] = GDB_FILL;
    }
    __asm__ volatile("sync" ::: "memory");
    gdb_build(c);
    int qid = -1;
    uint32_t wait = GDB_WAIT_UNBUILT;
    uint32_t elapsed = 0u;
    int list_state = -1;
    int draw_state = -1;
    int reset_rc = 0;
    int wedged = 0;
    if (!s_gdb_overflow) {
        PspGeListArgs args;
        memset(&args, 0, sizeof(args));
        args.size = sizeof(args);
        args.context = &s_gdb_ctx;
        sceKernelDcacheWritebackAll();
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        qid = sceGeListEnQueue(s_gdb_list, NULL, -1, &args);
        wait = gdb_wait(qid);
        elapsed = sceKernelGetSystemTimeLow() - t0;
        list_state = s_gdb_list_state;
        draw_state = sceGeDrawSync(1); /* the whole GE, for the record only */
        if (wait == GDB_WAIT_DEADLINE) {
            PspGeBreakParam param;
            memset(&param, 0, sizeof(param));
            reset_rc = sceGeBreak(1, &param);
            for (unsigned i = 0; i < GDB_WAIT_POLLS; i++) {
                draw_state = sceGeDrawSync(1);
                if (draw_state == PSP_GE_LIST_DONE) {
                    break;
                }
                sceKernelDelayThread(GDB_WAIT_POLL_US);
            }
            wedged = draw_state != PSP_GE_LIST_DONE;
        }
    }
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, wait, (uint32_t)reset_rc, s_gdb_n, c->zbw, s_gdb_nv};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    const char *status = wait == GDB_WAIT_REJECTED || wait == GDB_WAIT_UNBUILT ? "FAIL"
                         : wait == GDB_WAIT_DEADLINE ? "TIMEOUT" : "PASS";
    hle_record(row, status, (uint32_t)qid, draw, 9);
    /* Nothing was queued: the reads would show only the fill, so they are SKIP. */
    s_gdb_skip = wait == GDB_WAIT_REJECTED || wait == GDB_WAIT_UNBUILT;
    s_gdb_skip_result = wait;
    gdb_reads(c);
    s_gdb_skip = 0;
    return wedged;
}

/* Cells first.. as SKIP records with their usual word counts (all 0) and `result`. */
static void gdb_skip_from(uint32_t first, uint32_t result)
{
    static char row[64];
    s_gdb_skip = 1;
    s_gdb_skip_result = result;
    for (uint32_t i = first; i < GDB_CELL_COUNT; i++) {
        memset(s_gdb_out, 0, sizeof(s_gdb_out));
        snprintf(row, sizeof(row), "%s-draw", gdb_cells[i].name);
        hle_record(row, "SKIP", result, s_gdb_out, 9);
        gdb_reads(&gdb_cells[i]);
    }
    s_gdb_skip = 0;
}

static int hle_run(void)
{
    hle_step("display-check");
    void *top = NULL;
    int width = 0;
    int format = -1;
    const int fb_rc = sceDisplayGetFrameBuf(&top, &width, &format, PSP_DISPLAY_SETBUF_IMMEDIATE);
    const uint32_t address = (uint32_t)(uintptr_t)top;
    const int known = fb_rc >= 0 && top != NULL && width > 0 && width <= 4096 && format >= 0 &&
                      format <= 3;
    const uint32_t span = known ? (uint32_t)width * GDB_ROWS * (format == 3 ? 4u : 2u) : 0u;
    const int in_vram = (address & 0x0f800000u) == 0x04000000u;
    const uint32_t offset = address & 0x001fffffu;
    /* Diagnostic only: whether a scanned-out display would overlap the block. */
    const int overlap = known && in_vram && offset < GDB_FB_OFFSET + 2u * GDB_BLOCK_BYTES &&
                        offset + span > GDB_FB_OFFSET;
    /* #3343: draw only when no framebuffer is scanned out (result >= 0, null address); any
       scanout (the XMB keeps live data in 0x110000..0x13ffff) or an unreadable display refuses. */
    const int refuse = !(fb_rc >= 0 && top == NULL);
    int ge_idle = 0;
    uint32_t idle_polls = 0u;
    for (unsigned i = 0; !refuse && i < GDB_WAIT_POLLS; i++) {
        if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
            ge_idle = 1;
            break;
        }
        idle_polls++;
        sceKernelDelayThread(GDB_WAIT_POLL_US);
    }
    const uint32_t check[9] = {(uint32_t)fb_rc, address, (uint32_t)width, (uint32_t)format,
                               offset, span, (uint32_t)(refuse | (overlap << 1)), (uint32_t)ge_idle,
                               idle_polls};
    hle_record("display-check", refuse || !ge_idle ? "SKIP" : "PASS", address, check, 9);
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    const uint32_t edram[2] = {sceGeEdramGetSize(), vram};
    /* The block is addressed from 0x04000000: a different eDRAM address skips every cell. */
    const int vram_known = (vram & 0x3fffffffu) == 0x04000000u;
    hle_record("edram", vram_known ? "PASS" : "SKIP", edram[0], edram, 2);
    if (refuse || !ge_idle || !vram_known) {
        gdb_skip_from(0u, address);
        memset(s_gdb_out, 0, sizeof(s_gdb_out));
        hle_record("vram-restore", "SKIP", address, s_gdb_out, 2);
        return 1;
    }
    s_gdb_vram = (volatile uint32_t *)(uintptr_t)(0x44000000u + GDB_FB_OFFSET);
    s_gdb_zplain = (volatile uint16_t *)(uintptr_t)(0x44000000u + GDB_ZB_OFFSET);
    s_gdb_zview = (volatile uint16_t *)(uintptr_t)(0x44200000u + GDB_ZB_OFFSET);
    s_gdb_vtx_phys = (uint32_t)(uintptr_t)s_gdb_vtx & 0x0fffffffu;
    hle_step("vram-save");
    for (uint32_t i = 0; i < GDB_SAVE_WORDS; i++) {
        s_gdb_save[i] = s_gdb_vram[i];
    }
    for (uint32_t i = 0; i < GDB_CELL_COUNT; i++) {
        if (gdb_draw(i)) {
            /* The GE stayed busy after the reset: queue nothing more; the block is still restored. */
            gdb_skip_from(i + 1u, GDB_SKIP_WEDGED);
            break;
        }
    }
    hle_step("vram-restore");
    for (uint32_t i = 0; i < GDB_SAVE_WORDS; i++) {
        s_gdb_vram[i] = s_gdb_save[i];
    }
    __asm__ volatile("sync" ::: "memory");
    uint32_t mismatches = 0u;
    for (uint32_t i = 0; i < GDB_SAVE_WORDS; i++) {
        mismatches += s_gdb_vram[i] != s_gdb_save[i];
    }
    const uint32_t restore[2] = {GDB_SAVE_WORDS, mismatches};
    hle_record("vram-restore", mismatches == 0u ? "PASS" : "FAIL", 0, restore, 2);
    return 1;
}

#endif /* GE_CASE_DEPTH_BOUNDS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_DEPTH_ROUND

/* ==== GE depth rounding cells (PSP-GE-RASTER-003, #343) ====
 * Whether the GE truncates a fractional depth or rounds it to nearest, read as colour only.
 * The window, buffers, patterns, base state and record shape are ge-raster's GR_K_ZSPRITE
 * cells' (PSP-GE-RASTER-001's records are bound to the cell block it shares with
 * tests/native/hle_thread_selftest.c, so this section repeats what it needs instead of adding to
 * that block): a 64x32 8888 colour buffer at VRAM 0x100000 that the CPU clears, whose 16x4 window
 * x 16..31, y 8..11 holds gdr_rgba(5, i) at pixel i, and a depth buffer at 0x110000 that only the
 * GE writes (at its 0x2040-XOR addresses, within 0x110000..0x113fff). One 1x1 clear-mode,
 * depth-only through-mode sprite per window pixel writes that pixel's depth; the cell's words
 * then turn the depth test on with its function, and the test draw gives each pixel the source
 * colour gdr_rgba(1, i), so a pixel that passes shows it and one that fails keeps gdr_rgba(5, i).
 *
 *   zr-thru-eq  pixel i's depth is the through-mode z 32768 + gdr_thru_frac[i % 8]; the test is
 *               ge-raster's through-mode sprite (the 16x4 texture, REPLACE) at z 32768.0, EQUAL.
 *   zr-thru-gt  the same depths; the test sprite at z 32768.5, GREATER.
 *   zr-xf-eq    pixel i's depth is the integer 32768 + ((i >> 2) & 1); then, texture off, one
 *               transform-mode 1x1 sprite per pixel of colour gdr_rgba(1, i) whose window depth
 *               is that integer plus gdr_xf_frac[i % 4]: identity world and view matrices, a
 *               projection that passes view z through with w = 1, the viewport z scale 16384 and
 *               centre 32768, and vertex z (((i >> 2) & 1) + frac) / 16384, exact in float. EQUAL.
 *
 * The pass mask (bit i set when pixel i shows its source colour's RGB; the alpha byte is the
 * stencil byte, which the test draw leaves as the destination's: a development run showed it,
 * PSP-3000, XMB context, 2026-11-12 boot 195, built from 24acc82e, where comparing all 32 bits
 * gave a zero mask; not a recorded result) repeats one byte, bit k for i % 8 = k. What each
 * model would give (a reading key, not a prediction of the PSP's result):
 *               truncate   round half up   round half to even
 *   zr-thru-eq    0x1f         0x63              0x67
 *   zr-thru-gt    0xe0         0xe3              0x80
 *   zr-xf-eq      0xff         0x33              0x37
 * A 0x1f, 0xe0 or 0xff mask reads "truncate or reduced precision": the fractional depths need 17
 * to 24 significant bits (32768.25: 17, 32768.99609375: 24), and a GE that carried fewer into
 * the depth conversion (a 16-bit significand, the 24-bit command floats, a reduced viewport path)
 * loses the fraction of 32768 + f and, for f >= 0, matches truncation exactly. The table also
 * assumes the clear-mode depth write and the tested draw convert alike; a mask outside it means
 * they do not, and the raw `-rN` rows show how.
 *
 * Records per cell: `<cell>-draw` (9 words, ge-raster's shape: qid, the probe's own list's last
 * peek (sceGeListSync(qid, 1)), the whole GE's sceGeDrawSync(1) after the wait, elapsed us, how
 * the wait ended (GDR_WAIT_*: the probe's own list decides it, and sceGeBreak(1) runs only when
 * that list has not ended by the deadline), the sceGeBreak(1) result, the list length and the
 * window's FNV-1a 64 digest, low word first),
 * `<cell>-r0` .. `<cell>-r3` (the window rows, 16 pixels each), then `<cell>-pass` (4 words: the
 * pass mask of pixels 0..31 and of pixels 32..63, the number of pixels that kept their
 * destination and the number that hold neither colour). Every list is queued with a GE context
 * (PspGeListArgs), so the GE driver restores the GE state after a list that ends (after a
 * sceGeBreak(1) reset that is not established).
 *
 * The colour buffer at 0x100000 is not restored. It lies inside the XMB display buffer a
 * development run saw (boot 194: 0x88000..0x10ffff), and the depth words lie in the block the XMB
 * keeps live data in (0x110000..0x13ffff, #3343), so the case draws only when no framebuffer is
 * scanned out (gs_scanout_refusal: the game context; its measured run, boot 215, was in the XMB
 * context, before that rule). A refused launch records every cell SKIP with the refusal value as
 * its result. A write by another owner into the window between the clear and the read shows as
 * `-pass` word 3 (neither colour).
 *
 * After a sceGeBreak(1) reset, `-draw` word 2 is the whole GE's sceGeDrawSync(1) after the reset's
 * bounded idle wait; when the GE is still busy no later list is queued and every later record is
 * SKIP with its usual word count (all 0) and result GDR_SKIP_WEDGED. */

#define GDR_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GDR_ZB_OFFSET 0x00110000u   /* VRAM-relative depth buffer, stride 64 */
#define GDR_STRIDE 64u
#define GDR_ROWS 32u
#define GDR_WX 16u                  /* window x 16..31, y 8..11 */
#define GDR_WY 8u
#define GDR_WW 16u
#define GDR_WH 4u
#define GDR_N 64u
#define GDR_LIST_WORDS 256u
#define GDR_VTX_WORDS 1536u
#define GDR_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per draw */
#define GDR_WAIT_POLL_US 100u
#define GDR_WAIT_DONE 0u        /* the draw record's word 4: how the wait ended */
#define GDR_WAIT_FREED 1u
#define GDR_WAIT_DEADLINE 2u
#define GDR_WAIT_REJECTED 3u
#define GDR_SKIP_WEDGED 0xffffffffu /* the SKIP result once a reset left the GE busy */

/* xf 0: the through-mode test sprite at test_z; xf 1: the transform-mode sprites. w: the
   command words after the depth pass, as a ge-raster cell's; 0 ends them. */
struct gdr_cell {
    const char *name;
    uint8_t xf;
    float test_z;
    uint32_t w[3];
};

#define GDR_CELL_COUNT 3u
static const struct gdr_cell gdr_cells[GDR_CELL_COUNT] = {
    {"zr-thru-eq", 0u, 32768.0f, {0x23000001u, 0xde000002u, 0u}},
    {"zr-thru-gt", 0u, 32768.5f, {0x23000001u, 0xde000006u, 0u}},
    {"zr-xf-eq", 1u, 0.0f, {0x23000001u, 0xde000002u, 0x1e000000u}},
};
_Static_assert(sizeof(gdr_cells) / sizeof(gdr_cells[0]) == GDR_CELL_COUNT, "GDR_CELL_COUNT");

/* 0.99609375 (255/256) stands for 0.999: 32768.999 is 32769.0 in float, and 32768.99609375 is
   the largest float below 32769. Every depth 32768 + f is exact in float. */
static const float gdr_thru_frac[8] = {0.0f, 0.25f, 0.5f, 0.75f, 0.99609375f,
                                        -0.25f, -0.5f, -0.75f};
static const float gdr_xf_frac[4] = {0.0f, 0.25f, 0.5f, 0.75f};

static uint8_t s_gdr_tex[GDR_N * 4u] __attribute__((aligned(64)));
static uint32_t s_gdr_list[GDR_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gdr_vtx[GDR_VTX_WORDS] __attribute__((aligned(64)));
static PspGeContext s_gdr_ctx __attribute__((aligned(64)));
static uint32_t s_gdr_win[GDR_N];

/* gr_byte and gr_rgba of the ge-raster cell block, unchanged. */
static uint8_t gdr_byte(uint32_t seed, uint32_t i)
{
    static const uint8_t edge[8] = {0x00u, 0xffu, 0x01u, 0xfeu, 0x7fu, 0x80u, 0x40u, 0xc0u};
    const uint32_t slot = (i * 5u + seed * 11u) & 63u;
    if (slot < 8u) {
        return edge[slot];
    }
    uint32_t x = seed * 0x9e3779b9u + i * 0x85ebca6bu + 0x165667b1u;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    x *= 0x297a2d39u;
    x ^= x >> 15;
    return (uint8_t)(x >> 24);
}

static uint32_t gdr_rgba(uint32_t seed, uint32_t i)
{
    return (uint32_t)gdr_byte(seed, i) | ((uint32_t)gdr_byte(seed + 1u, i) << 8) |
           ((uint32_t)gdr_byte(seed + 2u, i) << 16) | ((uint32_t)gdr_byte(seed + 3u, i) << 24);
}

static uint32_t gdr_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t gdr_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* ge-raster's through-mode vertex: float u, v; 8888 colour; float x, y, z (type 0x80019f). */
static uint32_t gdr_tvtx(uint32_t *out, float u, float v, uint32_t col, float x, float y, float z)
{
    out[0] = gdr_fbits(u);
    out[1] = gdr_fbits(v);
    out[2] = col;
    out[3] = gdr_fbits(x);
    out[4] = gdr_fbits(y);
    out[5] = gdr_fbits(z);
    return 6u;
}

/* ge-raster's transform-mode vertex: 8888 colour; float x, y, z (type 0x19c), x and y in
   window pixels mapped to the view x, y the viewport maps back to them. */
static uint32_t gdr_xvtx(uint32_t *out, uint32_t col, float x, float y, float z)
{
    out[0] = col;
    out[1] = gdr_fbits((x - 32.0f) / 32.0f);
    out[2] = gdr_fbits((y - 16.0f) / 16.0f);
    out[3] = gdr_fbits(z);
    return 4u;
}

/* The depth pass (two vertices per window pixel), then the test draw's vertices. */
static uint32_t gdr_vertices(const struct gdr_cell *c, uint32_t *out)
{
    const float x0 = (float)GDR_WX, y0 = (float)GDR_WY;
    uint32_t n = 0;
    for (uint32_t i = 0; i < GDR_N; i++) {
        const float x = x0 + (float)(i % GDR_WW), y = y0 + (float)(i / GDR_WW);
        const float z = c->xf ? 32768.0f + (float)((i >> 2) & 1u)
                              : 32768.0f + gdr_thru_frac[i & 7u];
        n += gdr_tvtx(out + n, 0.0f, 0.0f, 0u, x, y, z);
        n += gdr_tvtx(out + n, 0.0f, 0.0f, 0u, x + 1.0f, y + 1.0f, z);
    }
    if (c->xf) {
        for (uint32_t i = 0; i < GDR_N; i++) {
            const float x = x0 + (float)(i % GDR_WW), y = y0 + (float)(i / GDR_WW);
            const float z = ((float)((i >> 2) & 1u) + gdr_xf_frac[i & 3u]) / 16384.0f;
            n += gdr_xvtx(out + n, gdr_rgba(1u, i), x, y, z);
            n += gdr_xvtx(out + n, gdr_rgba(1u, i), x + 1.0f, y + 1.0f, z);
        }
    } else {
        n += gdr_tvtx(out + n, 0.0f, 0.0f, 0x9aff7f20u, x0, y0, c->test_z);
        n += gdr_tvtx(out + n, (float)GDR_WW, (float)GDR_WH, 0x9aff7f20u, x0 + (float)GDR_WW,
                      y0 + (float)GDR_WH, c->test_z);
    }
    return n;
}

/* The cell's display list: ge-raster's base state and GR_K_ZSPRITE depth pass, the cell's
   words, then the test draw. Returns the word count. */
static uint32_t gdr_list(const struct gdr_cell *c, uint32_t vtx, uint32_t tex, uint32_t *out)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    static const float ident43[12] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    /* Clip z = view z and w = 1, so the viewport's z scale and centre give the window depth. */
    static const float proj[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                   0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const uint32_t full = (GDR_STRIDE - 1u) | ((GDR_ROWS - 1u) << 10);
    uint32_t n = 0;
#define GDR_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
    GDR_W(0x10, (vtx >> 8) & 0x000f0000u);
    GDR_W(0x9c, GDR_FB_OFFSET);
    GDR_W(0x9d, GDR_STRIDE);
    GDR_W(0xd2, 3u);
    GDR_W(0x9e, GDR_ZB_OFFSET);
    GDR_W(0x9f, GDR_STRIDE);
    GDR_W(0x15, 0);
    GDR_W(0x16, full);
    GDR_W(0xd4, 0);
    GDR_W(0xd5, full);
    GDR_W(0x4c, 0);
    GDR_W(0x4d, 0);
    GDR_W(0xd6, 0);
    GDR_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) {
        GDR_W(off_units[i], 0);
    }
    GDR_W(0x50, 0);             /* flat shading */
    GDR_W(0xd3, 0);             /* clear mode off */
    GDR_W(0xe7, 1);             /* depth writes off */
    GDR_W(0xe8, 0);
    GDR_W(0xe9, 0);
    GDR_W(0xdb, 0x00ff0001u);   /* alpha test ALWAYS */
    GDR_W(0xd8, 1);             /* colour test ALWAYS */
    GDR_W(0xd9, 0);
    GDR_W(0xda, 0);
    GDR_W(0xdc, 0x00ff0001u);   /* stencil test ALWAYS */
    GDR_W(0xdd, 0);             /* KEEP, KEEP, KEEP */
    GDR_W(0xde, 1);             /* depth test ALWAYS */
    GDR_W(0xdf, 0x32u);
    GDR_W(0xe0, 0);
    GDR_W(0xe1, 0);
    GDR_W(0xe6, 3);             /* logic op COPY */
    GDR_W(0xe2, 0x1d0cu);       /* the PSP SDK default dither matrix */
    GDR_W(0xe3, 0xf3e2u);
    GDR_W(0xe4, 0x0c1du);
    GDR_W(0xe5, 0xe2f3u);
    GDR_W(0xcf, 0);
    GDR_W(0xcd, 0);
    GDR_W(0xce, 0);
    GDR_W(0x55, 0xffffffu);
    GDR_W(0x58, 0xffu);
    GDR_W(0x1e, 1);             /* texture on: UV, linear, one level, 8888 */
    GDR_W(0xc0, 0);
    GDR_W(0xc2, 0);
    GDR_W(0xc3, 3);
    GDR_W(0xa0, tex);
    GDR_W(0xa8, ((tex >> 8) & 0x000f0000u) | GDR_WW);
    GDR_W(0xb8, (2u << 8) | 4u); /* 16x4 */
    GDR_W(0xc6, 0);             /* nearest */
    GDR_W(0xc7, 0x101u);        /* clamp u and v */
    GDR_W(0xc8, 0);
    GDR_W(0xc9, 0x103u);        /* REPLACE, RGBA */
    GDR_W(0xca, 0);
    GDR_W(0x48, gdr_fbits(1.0f) >> 8);
    GDR_W(0x49, gdr_fbits(1.0f) >> 8);
    GDR_W(0x4a, 0);
    GDR_W(0x4b, 0);
    GDR_W(0xcb, 0);             /* texture flush */
    GDR_W(0x12, 0x0080019fu);   /* through, float uv, 8888 colour, float position */
    GDR_W(0x01, vtx);
    GDR_W(0xe7, 0);
    GDR_W(0xd3, 0x401u);        /* clear mode, depth only: one 1x1 sprite per pixel */
    GDR_W(0x04, (6u << 16) | (2u * GDR_N));
    GDR_W(0xd3, 0);
    GDR_W(0xe7, 1);
    GDR_W(0x01, vtx + 2u * GDR_N * 24u);
    for (uint32_t i = 0; i < 3u && c->w[i] != 0u; i++) {
        out[n++] = c->w[i];
    }
    if (c->xf) {
        GDR_W(0x3a, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            GDR_W(0x3b, gdr_fbits(ident43[i]) >> 8);
        }
        GDR_W(0x3c, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            GDR_W(0x3d, gdr_fbits(ident43[i]) >> 8);
        }
        GDR_W(0x3e, 0);
        for (uint32_t i = 0; i < 16u; i++) {
            GDR_W(0x3f, gdr_fbits(proj[i]) >> 8);
        }
        GDR_W(0x42, gdr_fbits(32.0f) >> 8);    /* viewport: x = 32 + 32 X, y = 16 + 16 Y */
        GDR_W(0x43, gdr_fbits(16.0f) >> 8);
        GDR_W(0x44, gdr_fbits(16384.0f) >> 8); /* z = 32768 + 16384 Z */
        GDR_W(0x45, gdr_fbits(2048.0f) >> 8);
        GDR_W(0x46, gdr_fbits(2048.0f) >> 8);
        GDR_W(0x47, gdr_fbits(32768.0f) >> 8);
        GDR_W(0x4c, (2048u - 32u) << 4);
        GDR_W(0x4d, (2048u - 16u) << 4);
        GDR_W(0x12, 0x0000019cu);  /* transform, 8888 colour, float position */
        GDR_W(0x04, (6u << 16) | (2u * GDR_N));
    } else {
        GDR_W(0x04, (6u << 16) | 2u);
    }
    GDR_W(0x0f, 0);
    GDR_W(0x0c, 0);
#undef GDR_W
    return n;
}

/* FNV-1a 64 over the window's 64 result words, each little-endian (gr_digest). */
static uint64_t gdr_digest(const uint32_t *px)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GDR_N; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            h ^= (px[i] >> (8u * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}

/* Wait (bounded) for the probe's own list `qid`: GDR_WAIT_DONE when its peek reads
   PSP_GE_LIST_DONE, GDR_WAIT_FREED when it reads 0x80000100 (the slot was freed after the list
   ended: PSP-GE-SYNC-001 saw a completed list peek that within 1 ms when another GE client synced;
   only the list's end or a break frees it, and the probe breaks only after the deadline),
   GDR_WAIT_DEADLINE when neither by the deadline, GDR_WAIT_REJECTED when the enqueue failed. The
   last peek is left in s_gdr_list_state. Other clients' lists (the VSH's) do not decide it. */
static int s_gdr_list_state;

static uint32_t gdr_wait(int qid)
{
    s_gdr_list_state = qid;
    if (qid < 0) {
        return GDR_WAIT_REJECTED;
    }
    for (unsigned i = 0; i < GDR_WAIT_POLLS; i++) {
        s_gdr_list_state = sceGeListSync(qid, 1);
        if (s_gdr_list_state == PSP_GE_LIST_DONE) {
            return GDR_WAIT_DONE;
        }
        if ((uint32_t)s_gdr_list_state == 0x80000100u) {
            return GDR_WAIT_FREED;
        }
        sceKernelDelayThread(GDR_WAIT_POLL_US);
    }
    return GDR_WAIT_DEADLINE;
}

/* One cell: clear the block, write the window's destination pattern, queue the list with the GE
   context, wait (bounded), read the window back, then the `-draw`, `-rN` and `-pass` records. */
static int gdr_draw(const struct gdr_cell *c, uint32_t tex)
{
    static char row[64];
    hle_step(c->name);
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GDR_FB_OFFSET);
    for (unsigned i = 0; i < GDR_STRIDE * GDR_ROWS; i++) {
        fb[i] = 0u;
    }
    for (uint32_t i = 0; i < GDR_N; i++) {
        fb[(GDR_WY + i / GDR_WW) * GDR_STRIDE + GDR_WX + i % GDR_WW] = gdr_rgba(5u, i);
    }
    __asm__ volatile("sync" ::: "memory");
    (void)gdr_vertices(c, s_gdr_vtx);
    const uint32_t words = gdr_list(c, gdr_phys(s_gdr_vtx), tex, s_gdr_list);
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_gdr_ctx;
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gdr_list, NULL, -1, &args);
    const uint32_t wait = gdr_wait(qid);
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    const int list_state = s_gdr_list_state;
    int draw_state = sceGeDrawSync(1); /* the whole GE, for the record only */
    int reset_rc = 0;
    int wedged = 0;
    if (wait == GDR_WAIT_DEADLINE) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        reset_rc = sceGeBreak(1, &param);
        /* Word 2 becomes the whole GE's state after the reset's bounded idle wait. */
        for (unsigned i = 0; i < GDR_WAIT_POLLS; i++) {
            draw_state = sceGeDrawSync(1);
            if (draw_state == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GDR_WAIT_POLL_US);
        }
        wedged = draw_state != PSP_GE_LIST_DONE;
    }
    uint32_t pass[4] = {0u, 0u, 0u, 0u};
    for (uint32_t i = 0; i < GDR_N; i++) {
        const uint32_t p = fb[(GDR_WY + i / GDR_WW) * GDR_STRIDE + GDR_WX + i % GDR_WW];
        s_gdr_win[i] = p;
        if (((p ^ gdr_rgba(1u, i)) & 0x00ffffffu) == 0u) {
            pass[i / 32u] |= 1u << (i % 32u);
        } else if (((p ^ gdr_rgba(5u, i)) & 0x00ffffffu) == 0u) {
            pass[2]++;
        } else {
            pass[3]++;
        }
    }
    const uint64_t digest = gdr_digest(s_gdr_win);
    const uint32_t draw[9] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, wait, (uint32_t)reset_rc, words,
                              (uint32_t)digest, (uint32_t)(digest >> 32)};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    const char *status = wait == GDR_WAIT_REJECTED ? "FAIL"
                         : wait == GDR_WAIT_DEADLINE ? "TIMEOUT" : "PASS";
    hle_record(row, status, (uint32_t)qid, draw, 9);
    for (uint32_t y = 0; y < GDR_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", c->name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_gdr_win[y * GDR_WW], GDR_WW);
    }
    snprintf(row, sizeof(row), "%s-pass", c->name);
    hle_record(row, "PASS", 0, pass, 4);
    return wedged;
}

/* Cells first.. as SKIP records with their usual word counts (all 0) and `result`: GDR_SKIP_WEDGED
   after a reset left the GE busy, or a refused launch's refusal value (gs_scanout_refusal). */
static void gdr_skip_from(uint32_t first, uint32_t result)
{
    static char row[64];
    static const uint32_t zero[GDR_WW];
    for (uint32_t c = 0; c < GDR_CELL_COUNT; c++) {
        if (c < first) {
            continue;
        }
        snprintf(row, sizeof(row), "%s-draw", gdr_cells[c].name);
        hle_record(row, "SKIP", result, zero, 9);
        for (uint32_t y = 0; y < GDR_WH; y++) {
            snprintf(row, sizeof(row), "%s-r%u", gdr_cells[c].name, (unsigned int)y);
            hle_record(row, "SKIP", result, zero, GDR_WW);
        }
        snprintf(row, sizeof(row), "%s-pass", gdr_cells[c].name);
        hle_record(row, "SKIP", result, zero, 4);
    }
}

static int hle_run(void)
{
    const uint32_t refusal = gs_scanout_refusal();
    if (refusal != 0u) {
        gdr_skip_from(0u, refusal);
        return 1;
    }
    for (uint32_t i = 0; i < GDR_N; i++) {
        const uint32_t v = gdr_rgba(1u, i);
        for (uint32_t b = 0; b < 4u; b++) {
            s_gdr_tex[i * 4u + b] = (uint8_t)(v >> (8u * b));
        }
    }
    for (uint32_t i = 0; i < GDR_CELL_COUNT; i++) {
        if (gdr_draw(&gdr_cells[i], gdr_phys(s_gdr_tex))) {
            gdr_skip_from(i + 1u, GDR_SKIP_WEDGED); /* the GE stayed busy after the reset: queue nothing more */
            break;
        }
    }
    return 1;
}

#endif /* GE_CASE_DEPTH_ROUND */

#if PSP_ORACLE_CASE == GE_CASE_SOLID_TRIANGLE
#include <pspdisplay.h>
#include "ge_solid_triangle_inputs.h"

/* The external run guard owns GE and scanout for this single launch. The probe reads the
   display mode and both scanout slots itself and leaves the display untouched. It records
   what it read (`-guard`, sixteen words) before it acts on them, so a refusal names its
   cause, and it refuses before any write unless the EDRAM is the 2 MiB block at 0x04000000,
   the GE is idle, the display mode is the LCD's 480 by 272 and the scanout is in one of the
   two states it recognises as clear of EDRAM [0,1024):
     - both slots hold a known buffer inside EDRAM that starts at or after offset 1024; or
     - both slots hold no framebuffer at all (the call returns 0 with a null top address).
       That is what standalone PSPLink, the game context after a PSPLink reset, reports
       (PSP-CPU-TIMING-001, boots 47 and 49), and what sceDisplaySetFrameBuf(NULL, ...)
       leaves: no user buffer is scanned out, so no visible span exists to overlap the target.
   Every other state is refused: a failed call, an address outside the canonical EDRAM range
   or in a mirror, an unknown stride or format, a buffer that covers the target, and the
   two slots in different states (a pending change: somebody else is driving the display).
   The probe sets no display buffer of its own: that would change display state it would
   then have to restore, which reading alone never needs. */

/* The three operations only a PSP performs. tools/test_psp_oracle.py compiles the text
   between the SOLID_HOST_TESTED markers for the host, with these three and every sce call
   replaced by a mock (GeSolidTriangleProbeHostTests). */
static volatile uint32_t *solid_target(uint32_t base)
{
    return (volatile uint32_t *)(uintptr_t)(base | 0x40000000u);
}

static void solid_sync(void)
{
    __asm__ volatile("sync" ::: "memory");
}

static uint32_t solid_vertex_address(void)
{
    return (uint32_t)(uintptr_t)solid_vertices & 0x0fffffffu;
}

/* SOLID_HOST_TESTED_BEGIN */
enum {
    SOLID_SIDE = 16,
    SOLID_WORDS = SOLID_SIDE * SOLID_SIDE,
    SOLID_BYTES = SOLID_WORDS * 4,
    SOLID_EDRAM_BYTES = 0x00200000,
    SOLID_SCREEN_WIDTH = 480,
    SOLID_SCREEN_HEIGHT = 272,
    SOLID_WAIT_POLLS = 200,
    SOLID_WAIT_US = 1000,
    SOLID_CASE_COUNT = sizeof(solid_case_words) / sizeof(solid_case_words[0]),
    SOLID_PRESTATE_COUNT = sizeof(solid_prestate) / sizeof(solid_prestate[0]),
};
_Static_assert(SOLID_CASE_COUNT == 20, "pinned command-word count");
_Static_assert(sizeof(solid_vertices) == 48, "pinned vertex data size");
_Static_assert(sizeof(solid_identity) == 64, "two complete input digests");

/* The `-guard` record's words, in order: what the probe read, then its verdict. */
enum {
    SOLID_GUARD_EDRAM_SIZE,     /* sceGeEdramGetSize */
    SOLID_GUARD_EDRAM_BASE,     /* sceGeEdramGetAddr */
    SOLID_GUARD_GE_STATE,       /* sceGeDrawSync(1) */
    SOLID_GUARD_MODE_RESULT,    /* sceDisplayGetMode, then the mode, width and height it gave */
    SOLID_GUARD_MODE,
    SOLID_GUARD_WIDTH,
    SOLID_GUARD_HEIGHT,
    SOLID_GUARD_SLOT0,          /* the IMMEDIATE slot: result, address, stride, format */
    SOLID_GUARD_SLOT1 = SOLID_GUARD_SLOT0 + 4, /* the same four for NEXTFRAME */
    SOLID_GUARD_VERDICT = SOLID_GUARD_SLOT1 + 4,
    SOLID_GUARD_COUNT,
};
_Static_assert(SOLID_GUARD_COUNT == 16, "one sixteen-word guard record");

/* The verdict word. The probe goes on only when all four condition bits are set. */
enum {
    SOLID_OK_EDRAM_SIZE = 1 << 0,
    SOLID_OK_EDRAM_BASE = 1 << 1,
    SOLID_OK_GE_IDLE = 1 << 2,
    SOLID_OK_SCANOUT = 1 << 3,
    SOLID_OK_ALL = SOLID_OK_EDRAM_SIZE | SOLID_OK_EDRAM_BASE | SOLID_OK_GE_IDLE | SOLID_OK_SCANOUT,
    SOLID_OK_DISPLAY_MODE = 1 << 4, /* detail of the scanout condition: LCD, 480 by 272 */
    SOLID_SLOT0_SHIFT = 8,          /* detail: each slot's class, four bits each */
    SOLID_SLOT1_SHIFT = 12,
};

enum {
    SOLID_SLOT_UNKNOWN = 0,  /* the call failed, or a value the probe does not recognise */
    SOLID_SLOT_ABSENT = 1,   /* no framebuffer: nothing to overlap */
    SOLID_SLOT_DISJOINT = 2, /* a known EDRAM buffer that starts at or after the target's end */
    SOLID_SLOT_OVERLAP = 3,  /* a known EDRAM buffer that covers the target */
};

static PspGeContext s_solid_context __attribute__((aligned(64)));
static uint32_t s_solid_list[SOLID_PRESTATE_COUNT + SOLID_CASE_COUNT] __attribute__((aligned(64)));
static uint32_t s_solid_save[SOLID_WORDS];
static uint32_t s_solid_output[SOLID_WORDS];

static uint32_t solid_slot_class(const uint32_t *slot)
{
    const uint32_t result = slot[0], address = slot[1], stride = slot[2], format = slot[3];
    if (result != 0) return SOLID_SLOT_UNKNOWN;
    /* A null top address is the display's "no framebuffer" state. The stride and format the
       call still reports describe no memory, so they are recorded and not judged. */
    if (address == 0) return SOLID_SLOT_ABSENT;
    /* Use only the canonical EDRAM range and its uncached view. The mirror
       mapping is unqualified. */
    const uint32_t physical = address & ~0x40000000u;
    if (physical < 0x04000000u || physical >= 0x04000000u + SOLID_EDRAM_BYTES ||
        stride < SOLID_SCREEN_WIDTH || stride > 2048 || (stride & (stride - 1)) != 0 ||
        format > 3) return SOLID_SLOT_UNKNOWN;
    const uint32_t offset = physical - 0x04000000u;
    const uint32_t bytes = stride * SOLID_SCREEN_HEIGHT * (format == 3 ? 4u : 2u);
    if (bytes > SOLID_EDRAM_BYTES - offset) return SOLID_SLOT_UNKNOWN;
    return offset >= SOLID_BYTES ? SOLID_SLOT_DISJOINT : SOLID_SLOT_OVERLAP;
}

static uint32_t solid_guard_verdict(const uint32_t *guard)
{
    uint32_t verdict = 0;
    if (guard[SOLID_GUARD_EDRAM_SIZE] == SOLID_EDRAM_BYTES) verdict |= SOLID_OK_EDRAM_SIZE;
    if (guard[SOLID_GUARD_EDRAM_BASE] == 0x04000000u) verdict |= SOLID_OK_EDRAM_BASE;
    if (guard[SOLID_GUARD_GE_STATE] == PSP_GE_LIST_DONE) verdict |= SOLID_OK_GE_IDLE;
    const int mode_known = guard[SOLID_GUARD_MODE_RESULT] == 0 &&
                           guard[SOLID_GUARD_MODE] == PSP_DISPLAY_MODE_LCD &&
                           guard[SOLID_GUARD_WIDTH] == SOLID_SCREEN_WIDTH &&
                           guard[SOLID_GUARD_HEIGHT] == SOLID_SCREEN_HEIGHT;
    if (mode_known) verdict |= SOLID_OK_DISPLAY_MODE;
    const uint32_t slot0 = solid_slot_class(guard + SOLID_GUARD_SLOT0);
    const uint32_t slot1 = solid_slot_class(guard + SOLID_GUARD_SLOT1);
    verdict |= (slot0 << SOLID_SLOT0_SHIFT) | (slot1 << SOLID_SLOT1_SHIFT);
    /* Both slots in the same clear state. One absent and one present is a display change in
       progress, which the probe does not own. */
    if (mode_known && slot0 == slot1 &&
        (slot0 == SOLID_SLOT_ABSENT || slot0 == SOLID_SLOT_DISJOINT)) verdict |= SOLID_OK_SCANOUT;
    return verdict;
}

/* Reads only: nothing here changes GE, display or memory state. */
static void solid_guard_read(uint32_t *guard)
{
    guard[SOLID_GUARD_EDRAM_SIZE] = sceGeEdramGetSize();
    guard[SOLID_GUARD_EDRAM_BASE] = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    guard[SOLID_GUARD_GE_STATE] = (uint32_t)sceGeDrawSync(1);
    int mode = -1, width = 0, height = 0;
    guard[SOLID_GUARD_MODE_RESULT] = (uint32_t)sceDisplayGetMode(&mode, &width, &height);
    guard[SOLID_GUARD_MODE] = (uint32_t)mode;
    guard[SOLID_GUARD_WIDTH] = (uint32_t)width;
    guard[SOLID_GUARD_HEIGHT] = (uint32_t)height;
    for (int slot = PSP_DISPLAY_SETBUF_IMMEDIATE; slot <= PSP_DISPLAY_SETBUF_NEXTFRAME; slot++) {
        void *top = NULL;
        int stride = 0, format = -1;
        uint32_t *const out = guard + SOLID_GUARD_SLOT0 + 4 * slot;
        out[0] = (uint32_t)sceDisplayGetFrameBuf(&top, &stride, &format, slot);
        out[1] = (uint32_t)(uintptr_t)top;
        out[2] = (uint32_t)stride;
        out[3] = (uint32_t)format;
    }
    guard[SOLID_GUARD_VERDICT] = solid_guard_verdict(guard);
}

static int solid_guard_accepts(const uint32_t *guard)
{
    return (guard[SOLID_GUARD_VERDICT] & SOLID_OK_ALL) == SOLID_OK_ALL;
}

/* True when a fresh read gives exactly the recorded words: the state the `-guard` record
   names is then the state in force at the last check before the first write. */
static int solid_guard_unchanged(const uint32_t *recorded)
{
    uint32_t now[SOLID_GUARD_COUNT];
    solid_guard_read(now);
    return memcmp(now, recorded, sizeof(now)) == 0;
}

static int solid_wait_draw(int qid, uint32_t *out)
{
    for (unsigned poll = 0; poll < SOLID_WAIT_POLLS; poll++) {
        out[1] = (uint32_t)sceGeListSync(qid, 1);
        out[2] = (uint32_t)sceGeDrawSync(1);
        if (out[1] == PSP_GE_LIST_DONE && out[2] == PSP_GE_LIST_DONE) return 1;
        sceKernelDelayThread(SOLID_WAIT_US);
    }
    return 0;
}

static int hle_run(void)
{
    hle_step("display-and-ge-guard");
    uint32_t guard[SOLID_GUARD_COUNT];
    solid_guard_read(guard);
    /* Recorded before the verdict is acted on. Nothing has been written to VRAM or queued on
       the GE yet, and the guard is read again after this host I/O. */
    hle_record(HLE_CAMPAIGN_ID "-guard", solid_guard_accepts(guard) ? "PASS" : "SKIP", 0, guard,
               SOLID_GUARD_COUNT);
    if (!solid_guard_accepts(guard)) {
        hle_step("display-or-ge-guard-refused");
        return 0;
    }
    const uint32_t vertices = solid_vertex_address();
    if (vertices < 0x08000000u || vertices > 0x0c000000u - sizeof(solid_vertices) ||
        (vertices & 3u)) {
        hle_step("vertex-placement-refused");
        return 0;
    }
    memcpy(s_solid_list, solid_prestate, sizeof(solid_prestate));
    uint32_t *words = s_solid_list + SOLID_PRESTATE_COUNT;
    memcpy(words, solid_case_words, sizeof(solid_case_words));
    words[15] |= (vertices >> 24) << 16;
    words[16] |= vertices & 0x00ffffffu;

    /* Record preparation before the guarded span changes; keep host I/O out
       of the interval that may need VRAM or GE restoration. */
    hle_record(HLE_CAMPAIGN_ID "-input", "PASS", 0, solid_identity, 16);
    hle_step("guard-recheck-and-draw");
    if (!solid_guard_unchanged(guard)) {
        hle_step("display-or-ge-guard-changed");
        return 0;
    }
    if (sceGeSaveContext(&s_solid_context) != 0) {
        hle_step("ge-context-save-refused");
        return 0;
    }
    /* The list is now finalized. Flush cached writes before saving and
       clearing the uncached target, so a cached alias cannot undo the clear. */
    sceKernelDcacheWritebackAll();
    volatile uint32_t *const framebuffer = solid_target(guard[SOLID_GUARD_EDRAM_BASE]);
    for (unsigned i = 0; i < SOLID_WORDS; i++) s_solid_save[i] = framebuffer[i];
    s_solid_restore_pending = 1;
    if (s_hle_stop_requested || !solid_guard_unchanged(guard)) {
        s_solid_restore_pending = 0;
        hle_step("pre-write-refused");
        return 0;
    }
    for (unsigned i = 0; i < SOLID_WORDS; i++) framebuffer[i] = 0;
    solid_sync();
    uint32_t initial_nonzero = 0;
    for (unsigned i = 0; i < SOLID_WORDS; i++) initial_nonzero += framebuffer[i] != 0;
    int qid = -1;
    if (initial_nonzero == 0) qid = sceGeListEnQueue(s_solid_list, NULL, -1, NULL);
    uint32_t draw[4] = {(uint32_t)qid, UINT32_MAX, UINT32_MAX, initial_nonzero};
    int finished = qid >= 0 && solid_wait_draw(qid, draw);
    if (finished) {
        solid_sync();
        for (unsigned i = 0; i < SOLID_WORDS; i++) s_solid_output[i] = framebuffer[i];
    }

    /* Restore only after establishing quiescence and a scanout that is still clear of the
       target. On timeout we do not break somebody else's queue. If restoration cannot
       be verified, keep the module resident and return no pixel evidence. */
    uint32_t restore[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t after[SOLID_GUARD_COUNT];
    solid_guard_read(after);
    if (solid_guard_accepts(after)) {
        for (unsigned i = 0; i < SOLID_WORDS; i++) framebuffer[i] = s_solid_save[i];
        solid_sync();
        restore[0] = 0;
        for (unsigned i = 0; i < SOLID_WORDS; i++) restore[0] += framebuffer[i] != s_solid_save[i];
        restore[1] = (uint32_t)sceGeRestoreContext(&s_solid_context);
        if (restore[0] == 0 && restore[1] == 0) s_solid_restore_pending = 0;
    }
    hle_record(HLE_CAMPAIGN_ID "-draw", finished ? "PASS" : qid < 0 ? "FAIL" : "TIMEOUT",
               0, draw, 4);
    hle_record(HLE_CAMPAIGN_ID "-restore", s_solid_restore_pending ? "FAIL" : "PASS", 0, restore, 2);
    if (!finished || s_solid_restore_pending) return 0;
    for (unsigned y = 0; y < SOLID_SIDE; y++) {
        char row[48];
        snprintf(row, sizeof(row), HLE_CAMPAIGN_ID "-r%u", y);
        hle_record(row, "PASS", y, s_solid_output + y * SOLID_SIDE, SOLID_SIDE);
    }
    return 1;
}
/* SOLID_HOST_TESTED_END */
#endif /* GE_CASE_SOLID_TRIANGLE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_TRANSFER_MIRROR

#include <pspdisplay.h>
#include <pspsysmem.h>

/* ==== GE block transfers through the swizzled VRAM mirrors (PSP-GE-XFER-MIRROR-001, #3578) ====
 * Where the GE's transfer engine (TRXKICK) writes, and what it reads, when a rectangle runs
 * through the 0x04200000 or 0x04600000 view of VRAM or crosses 0x04200000 or 0x04400000. The
 * project's model (#3474) is the CPU view PSP-VRAM-MIRROR-001 measured: a byte at a guest
 * address lands at the physical VRAM byte a scalar store there uses (offset ^ 0x2040 in the
 * 0x04200000 view; bits 5..9 rotated left by one, then ^ 0x2040, in the 0x04600000 view;
 * linear in the 0x04000000 and 0x04400000 views). The alternative a cell separates it from is
 * "linear": the low 21 bits of the guest address, as if the view were not swizzled.
 *
 * Each cell is one display list of project-written command words (TRXSBP/TRXSBW,
 * TRXDBP/TRXDBW, TRXSPOS, TRXDPOS, TRXSIZE, TRXKICK with 32-bit pixels, FINISH, END), queued
 * with sceGeListEnQueue and waited for with a bounded sceGeDrawSync(1) poll.
 *
 *   The first two rows touch no VRAM: they check the queue path itself, and each record is
 *   written before the next list is queued (the 2026-12-08 and 2026-12-09 builds wrote the
 *   texture registers 0xa0, 0xa8, 0xa1 and 0xa9 where the transfer registers belong, and each
 *   took a syscall exception in the enqueue of its first transfer list).
 *   ctl-enq-empty     a list of FINISH and END only
 *   ctl-enq-ram       a 64x4 transfer from one RAM buffer to another; its known answer is all
 *                     256 words copied, and no VRAM row runs without it. A list that finishes
 *                     with fewer is FAIL, and every later row is SKIP with GX_CTL_RAM_FAILED
 *                     (0xa5a50100). A refused enqueue (FAIL) or a wait that times out
 *                     (TIMEOUT) makes every later row SKIP with GX_SENTINEL (0xa5a5a5a5), as
 *                     ctl-enq-empty does when it does not finish (ctl-enq-ram included).
 *
 *   Each transfer cell writes only the 256-byte VRAM granules that hold the CPU-view place or
 *   the linear place of one of its words, and the granule on each side of those ("the window").
 *   destination cells (RAM source -> VRAM): the window is filled with 0xc3c3c3c3 through the
 *     uncached plain view, the source word j is 0x5a000000 | cell << 16 | j, and after the
 *     transfer the window is read, and every other 256-byte granule whose checksum changed.
 *     A tagged word at physical offset p is counted "both" when p is both the CPU-view and the
 *     linear place of its guest address, "cpu" when only the CPU-view place, "linear" when only
 *     the linear place, "other" when neither; words never found are "missing"; an untagged word
 *     in the window that is not the fill is "unexpected"; "changed outside" counts granules
 *     outside the window whose checksum changed.
 *   source cells (VRAM -> RAM): the window word at physical offset p holds 0xb0000000 | p >> 2,
 *     the RAM destination is prefilled with 0xe1e1e1e1, and each destination word read back
 *     names the physical word the GE read for it, classified the same way ("missing": the word
 *     was not written; "unexpected": a word that is neither, such as one read outside the
 *     window).
 *   Before a cell its window is copied to a static buffer, and after the cell written back.
 *
 *   ctl-dst-plain     0x04100000, stride 64, 64x4      control in the plain view
 *   dst-cross-0420    0x041fdf00, stride 128, 128x17   #3474's shape: the last 256 bytes past
 *                                                      0x04200000
 *   dst-in-0420       0x04201fc0, stride 128, 64x4     inside the 0x04200000 view, across 64-byte
 *                                                      blocks and bit 13
 *   dst-in-0460       0x04601fc0, stride 128, 64x4     the same in the 0x04600000 view
 *   dst-cross-0440    0x043fdf00, stride 128, 128x17   from the 0x04200000 view into 0x04400000
 *   ctl-src-plain, src-cross-0420, src-in-0420, src-in-0460, src-cross-0440: the same five
 *                     rectangles as sources into RAM
 *
 * Per control row one record (7 words: sceGeListEnQueue's result, the list and draw states at
 * the end of the wait, the wait in microseconds, whether the GE went idle, sceGeBreak's result,
 * the word count; ctl-enq-ram adds the matching and the differing destination words). Per cell
 * one record `<cell>` (19 words): those seven, then both, cpu, linear, other, missing,
 * unexpected, duplicate counts, the first "other" word's index and physical offset, the first
 * missing index (GX_SENTINEL when none), the window's size in bytes and the changed-outside
 * count. A row whose list is refused or does not finish ends the run: nothing more is queued and
 * every later row is SKIP with GX_SENTINEL, except that after a cell gx-restore still compares
 * the checksums. A window larger than the static buffer is SKIP with its size as the result.
 *
 * Safety. VRAM is touched only in this project's game context: when sceDisplayGetFrameBuf
 * reports no framebuffer scanned out (result >= 0, null address), as the ge-raster family's
 * #3343 rule; otherwise every record is SKIP with the refusal as its result and nothing touches
 * VRAM or the GE. No VRAM is written outside a cell's window. Before the first VRAM write a
 * checksum of every 256-byte granule is taken, and after the last cell it is taken again
 * (`gx-restore`: granules that differ, whether the GE was idle). The module refuses to stop
 * while a list of this PRX may still be queued. */

#define GX_SENTINEL 0xA5A5A5A5u
#define GX_VRAM_BYTES 0x00200000u
#define GX_VRAM_WORDS (GX_VRAM_BYTES / 4u)
#define GX_GRANULE_SHIFT 8u
#define GX_GRANULES (GX_VRAM_BYTES >> GX_GRANULE_SHIFT)
#define GX_GRANULE_WORDS ((1u << GX_GRANULE_SHIFT) / 4u)
#define GX_FILL 0xc3c3c3c3u
#define GX_RAM_FILL 0xe1e1e1e1u
#define GX_MAX_WORDS (128u * 17u)
#define GX_WAIT_POLLS 5000u
#define GX_WAIT_POLL_US 100u
#define GX_OUT_WORDS 19u
#define GX_CELLS 10u
#define GX_CTL_W 64u
#define GX_CTL_H 4u
#define GX_SAVE_GRANULES 192u
#define GX_CTL_RAM_FAILED 0xA5A50100u  /* ctl-enq-ram finished without its 256 copied words */

struct gx_cell {
    const char *name;
    uint32_t to_vram;   /* 1: RAM -> VRAM; 0: VRAM -> RAM */
    uint32_t vram;      /* guest address of the VRAM side's top left pixel */
    uint32_t stride;    /* VRAM side's stride in pixels */
    uint32_t w;
    uint32_t h;
};

static const struct gx_cell s_gx_cells[GX_CELLS] = {
    {"ctl-dst-plain", 1u, 0x04100000u, 64u, 64u, 4u},
    {"dst-cross-0420", 1u, 0x041fdf00u, 128u, 128u, 17u},
    {"dst-in-0420", 1u, 0x04201fc0u, 128u, 64u, 4u},
    {"dst-in-0460", 1u, 0x04601fc0u, 128u, 64u, 4u},
    {"dst-cross-0440", 1u, 0x043fdf00u, 128u, 128u, 17u},
    {"ctl-src-plain", 0u, 0x04100000u, 64u, 64u, 4u},
    {"src-cross-0420", 0u, 0x041fdf00u, 128u, 128u, 17u},
    {"src-in-0420", 0u, 0x04201fc0u, 128u, 64u, 4u},
    {"src-in-0460", 0u, 0x04601fc0u, 128u, 64u, 4u},
    {"src-cross-0440", 0u, 0x043fdf00u, 128u, 128u, 17u},
};

static uint32_t s_gx_ram[GX_MAX_WORDS] __attribute__((aligned(64)));
static uint32_t s_gx_ram2[GX_CTL_W * GX_CTL_H] __attribute__((aligned(64)));
static uint32_t s_gx_list[16] __attribute__((aligned(64)));
static uint8_t s_gx_found[GX_MAX_WORDS];
static uint8_t s_gx_window[GX_GRANULES];
static uint32_t s_gx_save[GX_SAVE_GRANULES * GX_GRANULE_WORDS];
static uint32_t s_gx_sum[GX_GRANULES];
static uint32_t s_gx_sum_start[GX_GRANULES];

/* The uncached view of a RAM buffer of this PRX: the words the GE wrote, not the data cache's. */
static volatile uint32_t *gx_uncached(uint32_t *p)
{
    return (volatile uint32_t *)(uintptr_t)((uint32_t)(uintptr_t)p | 0x40000000u);
}

static volatile uint32_t *gx_vram(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)(vram | 0x40000000u);   /* uncached plain view */
}

/* The CPU view's physical offset of a guest VRAM address (PSP-VRAM-MIRROR-001). */
static uint32_t gx_cpu_offset(uint32_t address)
{
    const uint32_t mirror = (address >> 21) & 3u;
    uint32_t offset = address & 0x001fffffu;
    if (mirror == 1u) {
        offset ^= 0x2040u;
    } else if (mirror == 3u) {
        uint32_t bank = (offset >> 5) & 0x1fu;
        bank = ((bank << 1) | (bank >> 4)) & 0x1fu;
        offset = (offset & ~0x3e0u) | (bank << 5);
        offset ^= 0x2040u;
    }
    return offset;
}

static uint32_t gx_guest(const struct gx_cell *c, uint32_t j)
{
    return c->vram + (j / c->w) * c->stride * 4u + (j % c->w) * 4u;
}

static void gx_mark(uint32_t offset)
{
    const uint32_t g = (offset & 0x001fffffu) >> GX_GRANULE_SHIFT;
    s_gx_window[g] = 1;
    s_gx_window[(g + 1u) % GX_GRANULES] = 1;
    s_gx_window[(g + GX_GRANULES - 1u) % GX_GRANULES] = 1;
}

/* The cell's window: every granule holding the CPU-view or the linear place of one of its
   words, and its neighbours. Returns the window's size in bytes. */
static uint32_t gx_window(const struct gx_cell *c)
{
    memset(s_gx_window, 0, sizeof(s_gx_window));
    for (uint32_t j = 0; j < c->w * c->h; j++) {
        const uint32_t a = gx_guest(c, j);
        gx_mark(gx_cpu_offset(a));
        gx_mark(a);
    }
    uint32_t n = 0;
    for (uint32_t g = 0; g < GX_GRANULES; g++) {
        n += s_gx_window[g];
    }
    return n << GX_GRANULE_SHIFT;
}

static int gx_in_window(uint32_t word)
{
    return s_gx_window[(word * 4u) >> GX_GRANULE_SHIFT] != 0;
}

/* Count one found word j at physical offset p into out[7..], tracking duplicates. */
static void gx_classify(const struct gx_cell *c, uint32_t j, uint32_t p, uint32_t *out)
{
    const uint32_t a = gx_guest(c, j);
    const int cpu = gx_cpu_offset(a) == p;
    const int linear = (a & 0x001fffffu) == p;
    if (s_gx_found[j]) {
        out[13]++;
    }
    s_gx_found[j] = 1;
    if (cpu && linear) {
        out[7]++;
    } else if (cpu) {
        out[8]++;
    } else if (linear) {
        out[9]++;
    } else {
        if (out[10] == 0u) {
            out[14] = j;
            out[15] = p;
        }
        out[10]++;
    }
}

static uint32_t gx_transfer_list(uint32_t src, uint32_t src_w, uint32_t dst, uint32_t dst_w,
                                 uint32_t w, uint32_t h)
{
    uint32_t n = 0;
    /* TRANSFERSRC 0xb2, TRANSFERSRCW 0xb3, TRANSFERDST 0xb4, TRANSFERDSTW 0xb5 (src/rt/ge.c's
       GE_TRANSFER* names). The 2026-12-08 and 2026-12-09 builds wrote 0xa0, 0xa8, 0xa1 and 0xa9
       here, the texture-0 and texture-1 address and width registers, so TRXKICK ran on whatever
       the transfer registers held, and both launches took an exception in the enqueue. */
    s_gx_list[n++] = (0xb2u << 24) | (src & 0x00fffff0u);
    s_gx_list[n++] = (0xb3u << 24) | ((src >> 8) & 0x00ff0000u) | (src_w & 0x07f8u);
    s_gx_list[n++] = (0xb4u << 24) | (dst & 0x00fffff0u);
    s_gx_list[n++] = (0xb5u << 24) | ((dst >> 8) & 0x00ff0000u) | (dst_w & 0x07f8u);
    s_gx_list[n++] = 0xebu << 24;                               /* TRXSPOS 0,0 */
    s_gx_list[n++] = 0xecu << 24;                               /* TRXDPOS 0,0 */
    s_gx_list[n++] = (0xeeu << 24) | (w - 1u) | ((h - 1u) << 10); /* TRXSIZE */
    s_gx_list[n++] = (0xeau << 24) | 1u;                        /* TRXKICK, 32-bit */
    s_gx_list[n++] = 0x0fu << 24;                               /* FINISH */
    s_gx_list[n++] = 0x0cu << 24;                               /* END */
    return n;
}

static uint32_t gx_ram_address(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* Queue s_gx_list (`words` words) and wait (bounded), as ge-sample's gs_draw does: the data
   cache written back with sceKernelDcacheWritebackAll, then sceGeListEnQueue(list, NULL, -1,
   NULL). out[0..6]; returns 1 when the GE went idle. */
static int gx_enqueue(uint32_t words, uint32_t *out)
{
    sceKernelDcacheWritebackAll();
    s_gx_pending = 1;
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gx_list, NULL, -1, NULL);
    int list_state = qid;
    int draw_state = -1;
    int idle = 0;
    for (unsigned i = 0; qid >= 0 && i < GX_WAIT_POLLS; i++) {
        list_state = sceGeListSync(qid, 1);
        draw_state = sceGeDrawSync(1);
        idle = draw_state == PSP_GE_LIST_DONE;
        if (idle) {
            break;
        }
        sceKernelDelayThread(GX_WAIT_POLL_US);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int break_rc = 0;
    if (qid >= 0 && !idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        break_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GX_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GX_WAIT_POLL_US);
        }
    }
    if (qid < 0 || sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
        s_gx_pending = 0;
    }
    out[0] = (uint32_t)qid;
    out[1] = (uint32_t)list_state;
    out[2] = (uint32_t)draw_state;
    out[3] = elapsed;
    out[4] = (uint32_t)idle;
    out[5] = (uint32_t)break_rc;
    out[6] = words;
    return qid >= 0 && idle;
}

static const char *gx_status(const uint32_t *out, int idle)
{
    return (int)out[0] < 0 ? "FAIL" : idle ? "PASS" : "TIMEOUT";
}

/* ctl-enq-empty: FINISH and END only; no VRAM, no transfer. */
static int gx_ctl_empty(void)
{
    uint32_t out[7];
    hle_step("ctl-enq-empty");
    s_gx_list[0] = 0x0fu << 24;   /* FINISH */
    s_gx_list[1] = 0x0cu << 24;   /* END */
    const int idle = gx_enqueue(2u, out);
    hle_record("ctl-enq-empty", gx_status(out, idle), out[0], out, 7);
    return idle;
}

/* ctl-enq-ram: a 64x4 transfer from s_gx_ram to s_gx_ram2; no VRAM. Its known answer is all
   GX_CTL_W * GX_CTL_H words copied: a list that goes idle with any other count is FAIL. Returns
   0 for the known answer, GX_SENTINEL when the list did not finish, GX_CTL_RAM_FAILED when it
   finished without the known answer; hle_run runs no VRAM row unless it is 0. */
static uint32_t gx_ctl_ram(void)
{
    uint32_t out[9];
    hle_step("ctl-enq-ram");
    const uint32_t n = GX_CTL_W * GX_CTL_H;
    for (uint32_t j = 0; j < n; j++) {
        s_gx_ram[j] = 0x3c000000u | j;
        s_gx_ram2[j] = GX_RAM_FILL;
    }
    const uint32_t words = gx_transfer_list(gx_ram_address(s_gx_ram), GX_CTL_W,
                                            gx_ram_address(s_gx_ram2), GX_CTL_W, GX_CTL_W, GX_CTL_H);
    const int idle = gx_enqueue(words, out);
    volatile uint32_t *ram2 = gx_uncached(s_gx_ram2);
    out[7] = 0u;
    out[8] = 0u;
    for (uint32_t j = 0; j < n; j++) {
        if (ram2[j] == (0x3c000000u | j)) {
            out[7]++;
        } else {
            out[8]++;
        }
    }
    const int copied = out[7] == n;
    hle_record("ctl-enq-ram", idle && !copied ? "FAIL" : gx_status(out, idle), out[0], out, 9);
    return !idle ? GX_SENTINEL : copied ? 0u : GX_CTL_RAM_FAILED;
}

static uint32_t gx_granule_sum(volatile const uint32_t *vram, uint32_t g)
{
    uint32_t sum = 0x9e3779b9u;
    const uint32_t base = g * GX_GRANULE_WORDS;
    for (uint32_t k = 0; k < GX_GRANULE_WORDS; k++) {
        sum = ((sum << 5) | (sum >> 27)) ^ vram[base + k];
    }
    return sum;
}

static int gx_cell(uint32_t index, const struct gx_cell *c)
{
    volatile uint32_t *vram = gx_vram();
    volatile uint32_t *ram = gx_uncached(s_gx_ram);
    const uint32_t n = c->w * c->h;
    uint32_t out[GX_OUT_WORDS];
    for (unsigned i = 0; i < GX_OUT_WORDS; i++) {
        out[i] = 0u;
    }
    out[14] = GX_SENTINEL;
    out[15] = GX_SENTINEL;
    out[16] = GX_SENTINEL;
    memset(s_gx_found, 0, sizeof(s_gx_found));
    hle_step(c->name);
    out[17] = gx_window(c);
    if (out[17] > (GX_SAVE_GRANULES << GX_GRANULE_SHIFT)) {
        hle_record(c->name, "SKIP", out[17], out, GX_OUT_WORDS);
        return 1;
    }

    /* Save the window, checksum every other granule, then fill the window. */
    uint32_t k = 0;
    for (uint32_t g = 0; g < GX_GRANULES; g++) {
        if (s_gx_window[g]) {
            for (uint32_t w = 0; w < GX_GRANULE_WORDS; w++) {
                s_gx_save[k * GX_GRANULE_WORDS + w] = vram[g * GX_GRANULE_WORDS + w];
            }
            k++;
        } else {
            s_gx_sum[g] = gx_granule_sum(vram, g);
        }
    }
    for (uint32_t i = 0; i < GX_VRAM_WORDS; i++) {
        if (gx_in_window(i)) {
            vram[i] = c->to_vram ? GX_FILL : 0xb0000000u | i;
        }
    }
    for (uint32_t j = 0; j < n; j++) {
        s_gx_ram[j] = c->to_vram ? 0x5a000000u | (index << 16) | j : GX_RAM_FILL;
    }
    __asm__ volatile("sync" ::: "memory");
    const uint32_t src = c->to_vram ? gx_ram_address(s_gx_ram) : c->vram;
    const uint32_t src_w = c->to_vram ? c->w : c->stride;
    const uint32_t dst = c->to_vram ? c->vram : gx_ram_address(s_gx_ram);
    const uint32_t dst_w = c->to_vram ? c->stride : c->w;
    const int idle = gx_enqueue(gx_transfer_list(src, src_w, dst, dst_w, c->w, c->h), out);

    for (uint32_t g = 0; g < GX_GRANULES; g++) {
        const int inside = s_gx_window[g] != 0;
        if (!inside) {
            if (gx_granule_sum(vram, g) == s_gx_sum[g]) {
                continue;
            }
            out[18]++;
        }
        if (!c->to_vram) {
            continue;
        }
        for (uint32_t w = 0; w < GX_GRANULE_WORDS; w++) {
            const uint32_t i = g * GX_GRANULE_WORDS + w;
            const uint32_t v = vram[i];
            if (inside && v == GX_FILL) {
                continue;
            }
            const uint32_t j = v & 0xffffu;
            if ((v >> 24) == 0x5au && ((v >> 16) & 0xffu) == index && j < n) {
                gx_classify(c, j, i * 4u, out);
            } else if (inside) {
                out[12]++;
            }
        }
    }
    if (!c->to_vram) {
        for (uint32_t j = 0; j < n; j++) {
            const uint32_t v = ram[j];
            const uint32_t i = v & 0x00ffffffu;
            if ((v >> 24) == 0xb0u && i < GX_VRAM_WORDS && gx_in_window(i)) {
                gx_classify(c, j, i * 4u, out);
            } else if (v != GX_RAM_FILL) {
                out[12]++;
            }
        }
    }
    for (uint32_t j = 0; j < n; j++) {
        if (!s_gx_found[j]) {
            if (out[11] == 0u) {
                out[16] = j;
            }
            out[11]++;
        }
    }
    k = 0;
    for (uint32_t g = 0; g < GX_GRANULES; g++) {
        if (s_gx_window[g]) {
            for (uint32_t w = 0; w < GX_GRANULE_WORDS; w++) {
                vram[g * GX_GRANULE_WORDS + w] = s_gx_save[k * GX_GRANULE_WORDS + w];
            }
            k++;
        }
    }
    __asm__ volatile("sync" ::: "memory");
    hle_record(c->name, gx_status(out, idle), out[0], out, GX_OUT_WORDS);
    return idle;
}

static uint32_t gx_scanout_refusal(void)
{
    hle_step("display-check");
    void *top = NULL;
    int width = 0;
    int format = -1;
    const int fb_rc = sceDisplayGetFrameBuf(&top, &width, &format, PSP_DISPLAY_SETBUF_IMMEDIATE);
    if (fb_rc < 0) {
        return (uint32_t)fb_rc;
    }
    return (uint32_t)(uintptr_t)top;
}

static void gx_skip_from(unsigned first_cell, int ram_row, uint32_t why)
{
    static const uint32_t zero[GX_OUT_WORDS];
    if (ram_row) {
        hle_record("ctl-enq-ram", "SKIP", why, zero, 9);
    }
    for (uint32_t i = first_cell; i < GX_CELLS; i++) {
        hle_record(s_gx_cells[i].name, "SKIP", why, zero, GX_OUT_WORDS);
    }
}

static int hle_run(void)
{
    static const uint32_t zero[GX_OUT_WORDS];
    const uint32_t refusal = gx_scanout_refusal();
    if (refusal != 0u) {
        hle_record("ctl-enq-empty", "SKIP", refusal, zero, 7);
        gx_skip_from(0u, 1, refusal);
        hle_record("gx-restore", "SKIP", refusal, zero, 3);
        return 1;
    }
    if (!gx_ctl_empty()) {
        gx_skip_from(0u, 1, GX_SENTINEL);
        hle_record("gx-restore", "SKIP", GX_SENTINEL, zero, 3);
        return 0;
    }
    const uint32_t why = gx_ctl_ram();
    if (why != 0u) {
        /* The RAM control did not finish, or did not copy its 256 words: no VRAM row runs. */
        gx_skip_from(0u, 0, why);
        hle_record("gx-restore", "SKIP", why, zero, 3);
        return 0;
    }
    int going = 1;

    hle_step("vram-checksum");
    volatile uint32_t *vram = gx_vram();
    for (uint32_t g = 0; g < GX_GRANULES; g++) {
        s_gx_sum_start[g] = gx_granule_sum(vram, g);
    }
    for (uint32_t i = 0; i < GX_CELLS; i++) {
        if (going) {
            going = gx_cell(i, &s_gx_cells[i]);
        } else {
            hle_record(s_gx_cells[i].name, "SKIP", GX_SENTINEL, zero, GX_OUT_WORDS);
        }
    }

    hle_step("vram-compare");
    uint32_t restore[3] = {0u, (uint32_t)(sceGeDrawSync(1) == PSP_GE_LIST_DONE), 0u};
    for (uint32_t g = 0; g < GX_GRANULES; g++) {
        restore[0] += gx_granule_sum(vram, g) != s_gx_sum_start[g];
    }
    hle_record("gx-restore", restore[0] == 0u ? "PASS" : "FAIL", restore[0], restore, 3);
    return going && restore[0] == 0u;
}

#endif /* GE_CASE_TRANSFER_MIRROR */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_FAMILY || PSP_ORACLE_CASE == GE_CASE_FAMILY_EDGES || \
    PSP_ORACLE_CASE == GE_CASE_CORNER_GRID

/* ==== GE family cells (PSP-GE-FAMILY-001, #2808) ====
 * This block is carried byte for byte by tests/fixtures/psp_oracle/probe_ge_sample.c (the PSP
 * side, CASE=ge-family) and tests/native/hle_thread_selftest.c (the software GE side);
 * tools/test_psp_oracle.py pins the copies. Each cell is one display list of project-written
 * command words over generated bytes (no game data). It draws into the 16x4 window x 16..31,
 * y 8..11 of a 64x32 8888 colour buffer at VRAM offset GF_FB_OFFSET, whose window holds
 * gf_dst() and whose other pixels are 0 before the list runs; the result is the window's 64
 * pixels. The base state turns every per-fragment unit off: no depth or stencil buffer is read
 * or written. The families are the ones PSP-GE-RASTER-001 leaves out: back-face culling, the
 * scissor and region rectangles inside the surface, 8-bit and 16-bit index buffers and what a
 * PRIM leaves in the vertex and index addresses, vertex formats, swizzled, 16-bit and 32-bit
 * index and DXT textures, the drawing area's edge and the near and far planes. The last twenty
 * cells are material colours (#5669), highlights beside the texture (#5671), a depth buffer that
 * ends where video memory ends (#5670; it is read and never written), lines longer than 2048
 * pixels (#5674) and DXT blocks with equal colours (#5608). */

#define GF_FB_OFFSET 0x00100000u   /* VRAM-relative colour buffer, stride 64, 32 rows */
#define GF_ZB_OFFSET 0x00110000u   /* set, but never read or written */
#define GF_STRIDE 64u
#define GF_ROWS 32u
#define GF_WX 16u                  /* window x 16..31, y 8..11 */
#define GF_WY 8u
#define GF_WW 16u
#define GF_WH 4u
#define GF_N 64u
#define GF_LIST_WORDS 320u
#define GF_VTX_BYTES 4096u
#define GF_IDX_BYTES 64u
#define GF_TEX_BYTES 512u
#define GF_CLUT_BYTES 1024u

/* GF_K_PAIR: a red and a green triangle of opposite winding. GF_K_STRIP and GF_K_FAN: one
   primitive whose last triangle winds the other way. GF_K_SPRITE: the textured window.
   GF_K_DOTS: 64 sprites of one pixel. GF_K_INDEX: eight coloured columns, drawn in part.
   GF_K_BAND: one triangle over the window with a far vertex. GF_K_QUAD: two triangles over the
   window that face the viewer. GF_K_LINE: one line through the window. */
enum { GF_K_PAIR, GF_K_STRIP, GF_K_FAN, GF_K_SPRITE, GF_K_DOTS, GF_K_INDEX, GF_K_BAND, GF_K_QUAD,
       GF_K_LINE };
/* Transform mode; textured; white window; the viewport maps z -1..1 to 0..65535, not to 32768;
   the material and lamp 0 are set; the texture is gf_blocks() and not a stream. */
enum { GF_XF = 1, GF_TEX = 2, GF_WHITE = 4, GF_ZMAP = 8, GF_LIT = 16, GF_BLK = 32 };
enum { GF_I_8 = 1, GF_I_16, GF_I_8ODD, GF_I_16ODD, GF_I_8TWICE, GF_I_NONETWICE, GF_I_8THENNONE };

/* arg: the texture's first row (GF_K_SPRITE), the GF_I_* form or the gf_bands row; vt: the
   vertex type without the through bit; tfmt: TEXFORMAT (textured cells); seed: of the texture's
   bytes; w: command words applied after the base state, 0 ends them. */
struct gf_cell {
    const char *name;
    uint8_t kind, flags, arg, tfmt, seed;
    uint16_t vt;
    uint32_t w[8];
};

#define GF_VC 0x19cu               /* 8888 colour, float position */
#define GF_VT 0x183u               /* float u, v and position */
#define GF_VN 0x1e0u               /* float normal and position, no colour */
#define GF_VNC 0x1fcu              /* 8888 colour, float normal and position */
#define GF_VTN 0x1e3u              /* float u, v, normal and position */
#define GF_CELL_COUNT 95u
static const struct gf_cell gf_cells[GF_CELL_COUNT] = {
    {"cu-thr-f0", GF_K_PAIR, 0, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000000u}},
    {"cu-thr-f1", GF_K_PAIR, 0, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000001u}},
    {"cu-xf-f0", GF_K_PAIR, GF_XF, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000000u}},
    {"cu-xf-f1", GF_K_PAIR, GF_XF, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000001u}},
    {"cu-strip-thr-f0", GF_K_STRIP, 0, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000000u}},
    {"cu-strip-thr-f1", GF_K_STRIP, 0, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000001u}},
    {"cu-strip-xf-f0", GF_K_STRIP, GF_XF, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000000u}},
    {"cu-strip-xf-f1", GF_K_STRIP, GF_XF, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000001u}},
    {"cu-fan-xf-f0", GF_K_FAN, GF_XF, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000000u}},
    {"cu-fan-xf-f1", GF_K_FAN, GF_XF, 0, 0, 0, GF_VC, {0x1d000001u, 0x9b000001u}},
    {"cu-spr-thr-f0", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0x1d000001u, 0x9b000000u}},
    {"cu-spr-thr-f1", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0x1d000001u, 0x9b000001u}},
    {"cu-spr-xf-f0", GF_K_SPRITE, GF_XF | GF_TEX, 0, 3, 1, GF_VT, {0x1d000001u, 0x9b000000u}},
    {"cu-spr-xf-f1", GF_K_SPRITE, GF_XF | GF_TEX, 0, 3, 1, GF_VT, {0x1d000001u, 0x9b000001u}},
    {"sc-sub", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0xd4002413u, 0xd500281bu}},
    {"sc-1px", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0xd4002415u, 0xd5002415u}},
    {"sc-inv-x", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0xd400241bu, 0xd5002813u}},
    {"rg-end", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0x1600281bu}},
    {"rg-start", GF_K_SPRITE, GF_TEX, 0, 3, 1, GF_VT, {0x15002413u}},
    {"ix-8", GF_K_INDEX, 0, GF_I_8, 0, 0, GF_VC, {0}},
    {"ix-16", GF_K_INDEX, 0, GF_I_16, 0, 0, GF_VC, {0}},
    {"ix-8-odd", GF_K_INDEX, 0, GF_I_8ODD, 0, 0, GF_VC, {0}},
    {"ix-16-odd", GF_K_INDEX, 0, GF_I_16ODD, 0, 0, GF_VC, {0}},
    {"ix-8-twice", GF_K_INDEX, 0, GF_I_8TWICE, 0, 0, GF_VC, {0}},
    {"ix-none-twice", GF_K_INDEX, 0, GF_I_NONETWICE, 0, 0, GF_VC, {0}},
    {"ix-8-then-none", GF_K_INDEX, 0, GF_I_8THENNONE, 0, 0, GF_VC, {0}},
    {"vf-c565", GF_K_DOTS, 0, 0, 0, 0, 0x190u, {0}},
    {"vf-c5551", GF_K_DOTS, 0, 0, 0, 0, 0x194u, {0}},
    {"vf-c4444", GF_K_DOTS, 0, 0, 0, 0, 0x198u, {0}},
    {"vf-xf-p8", GF_K_PAIR, GF_XF, 0, 0, 0, 0x09cu, {0}},
    {"vf-xf-p16", GF_K_PAIR, GF_XF, 0, 0, 0, 0x11cu, {0}},
    {"vf-thr-p8", GF_K_PAIR, 0, 0, 0, 0, 0x09cu, {0}},
    {"vf-xf-t8", GF_K_SPRITE, GF_XF | GF_TEX, 0, 3, 1, 0x181u, {0}},
    {"vf-xf-t16", GF_K_SPRITE, GF_XF | GF_TEX, 0, 3, 1, 0x182u, {0}},
    {"vf-xf-t8-c565-p16", GF_K_SPRITE, GF_XF | GF_TEX, 0, 3, 1, 0x111u, {0}},
    {"tx-8888", GF_K_SPRITE, GF_TEX, 2, 3, 1, GF_VT, {0}},
    {"tx-sw-8888", GF_K_SPRITE, GF_TEX, 2, 3, 1, GF_VT, {0xc2000001u}},
    {"tx-sw-565", GF_K_SPRITE, GF_TEX, 2, 0, 2, GF_VT, {0xc2000001u}},
    {"tx-sw-c4", GF_K_SPRITE, GF_TEX, 2, 4, 3, GF_VT, {0xc2000001u}},
    {"tx-sw-c8", GF_K_SPRITE, GF_TEX, 2, 5, 4, GF_VT, {0xc2000001u}},
    {"tx-sw-c16", GF_K_SPRITE, GF_TEX, 2, 6, 5, GF_VT, {0xc2000001u}},
    {"tx-sw-c32", GF_K_SPRITE, GF_TEX, 2, 7, 6, GF_VT, {0xc2000001u}},
    {"tx-c16", GF_K_SPRITE, GF_TEX, 0, 6, 7, GF_VT, {0}},
    {"tx-c16-s8", GF_K_SPRITE, GF_TEX, 0, 6, 7, GF_VT, {0xc500ff23u}},
    {"tx-c32", GF_K_SPRITE, GF_TEX, 0, 7, 8, GF_VT, {0}},
    {"tx-c32-s8", GF_K_SPRITE, GF_TEX, 0, 7, 8, GF_VT, {0xc500ff23u}},
    {"tx-c32-s16", GF_K_SPRITE, GF_TEX, 0, 7, 8, GF_VT, {0xc500ff43u}},
    {"tx-c32-s24", GF_K_SPRITE, GF_TEX, 0, 7, 8, GF_VT, {0xc500ff63u}},
    {"tx-dxt1-a", GF_K_SPRITE, GF_TEX, 0, 8, 9, GF_VT, {0}},
    {"tx-dxt1-b", GF_K_SPRITE, GF_TEX, 4, 8, 9, GF_VT, {0}},
    {"tx-dxt3-a", GF_K_SPRITE, GF_TEX, 0, 9, 10, GF_VT, {0}},
    {"tx-dxt3-b", GF_K_SPRITE, GF_TEX, 4, 9, 10, GF_VT, {0}},
    {"tx-dxt5-a", GF_K_SPRITE, GF_TEX, 0, 10, 11, GF_VT, {0}},
    {"tx-dxt5-b", GF_K_SPRITE, GF_TEX, 4, 10, 11, GF_VT, {0}},
    /* The texel's alpha as grey: white window, blended with factors FIX 0 and source alpha. */
    {"al-dxt1", GF_K_SPRITE, GF_TEX | GF_WHITE, 0, 8, 9, GF_VT, {0x21000001u, 0xdf00002au}},
    {"al-dxt3", GF_K_SPRITE, GF_TEX | GF_WHITE, 0, 9, 10, GF_VT, {0x21000001u, 0xdf00002au}},
    {"al-dxt5-a", GF_K_SPRITE, GF_TEX | GF_WHITE, 0, 10, 11, GF_VT, {0x21000001u, 0xdf00002au}},
    {"al-dxt5-b", GF_K_SPRITE, GF_TEX | GF_WHITE, 4, 10, 11, GF_VT, {0x21000001u, 0xdf00002au}},
    {"gb-in", GF_K_BAND, GF_XF, 0, 0, 0, GF_VC, {0}},
    {"gb-last", GF_K_BAND, GF_XF, 1, 0, 0, GF_VC, {0}},
    {"gb-edge", GF_K_BAND, GF_XF, 2, 0, 0, GF_VC, {0}},
    {"gb-over", GF_K_BAND, GF_XF, 3, 0, 0, GF_VC, {0}},
    {"gb-under", GF_K_BAND, GF_XF, 4, 0, 0, GF_VC, {0}},
    {"nf-near1", GF_K_BAND, GF_XF, 5, 0, 0, GF_VC, {0}},
    {"nf-near3", GF_K_BAND, GF_XF, 6, 0, 0, GF_VC, {0}},
    {"nf-far1", GF_K_BAND, GF_XF, 7, 0, 0, GF_VC, {0}},
    {"nf-far3", GF_K_BAND, GF_XF, 8, 0, 0, GF_VC, {0}},
    {"nf-near1-c", GF_K_BAND, GF_XF, 5, 0, 0, GF_VC, {0x1c000001u}},
    {"nf-near3-c", GF_K_BAND, GF_XF, 6, 0, 0, GF_VC, {0x1c000001u}},
    {"nf-far1-c", GF_K_BAND, GF_XF, 7, 0, 0, GF_VC, {0x1c000001u}},
    {"nf-far3-c", GF_K_BAND, GF_XF, 8, 0, 0, GF_VC, {0x1c000001u}},
    {"nf-near1-z", GF_K_BAND, GF_XF | GF_ZMAP, 5, 0, 0, GF_VC, {0}},
    {"nf-far1-z", GF_K_BAND, GF_XF | GF_ZMAP, 7, 0, 0, GF_VC, {0}},
    {"nf-near1-zc", GF_K_BAND, GF_XF | GF_ZMAP, 5, 0, 0, GF_VC, {0x1c000001u}},
    {"nf-far1-zc", GF_K_BAND, GF_XF | GF_ZMAP, 7, 0, 0, GF_VC, {0x1c000001u}},
    /* 0x55 ambient, 0x56 diffuse, 0x53 colours taken from the vertex, 0x5c the scene's light. */
    {"ma-ad-lit", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN, {0x5cffffffu, 0x550000ffu, 0x5600ff00u}},
    {"ma-da-lit", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN, {0x5cffffffu, 0x5600ff00u, 0x550000ffu}},
    {"ma-ad-unlit", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN, {0x17000000u, 0x550000ffu, 0x5600ff00u}},
    {"ma-da-unlit", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN, {0x17000000u, 0x5600ff00u, 0x550000ffu}},
    {"ma-upd-none", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN,
     {0x5c404040u, 0x18000001u, 0x53000007u, 0x550000ffu, 0x5600ff00u}},
    {"ma-upd-col", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VNC,
     {0x5c404040u, 0x18000001u, 0x53000007u, 0x550000ffu, 0x5600ff00u}},
    /* 0x5e: the highlight in a colour of its own. 0xc9: MODULATE or REPLACE. */
    {"sp-one", GF_K_QUAD, GF_XF | GF_LIT | GF_TEX, 0, 3, 1, GF_VTN,
     {0x18000001u, 0x5f000001u, 0x56404040u, 0x57606060u, 0xc9000100u}},
    {"sp-two", GF_K_QUAD, GF_XF | GF_LIT | GF_TEX, 0, 3, 1, GF_VTN,
     {0x18000001u, 0x5f000001u, 0x56404040u, 0x57606060u, 0xc9000100u, 0x5e000001u}},
    {"sp-two-replace", GF_K_QUAD, GF_XF | GF_LIT | GF_TEX, 0, 3, 1, GF_VTN,
     {0x18000001u, 0x5f000001u, 0x56404040u, 0x57606060u, 0x5e000001u}},
    {"sp-one-notex", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN,
     {0x18000001u, 0x5f000001u, 0x56404040u, 0x57606060u}},
    {"sp-two-notex", GF_K_QUAD, GF_XF | GF_LIT, 0, 0, 0, GF_VN,
     {0x18000001u, 0x5f000001u, 0x56404040u, 0x57606060u, 0x5e000001u}},
    /* Depth test ALWAYS with depth writes off: the 256 rows of 256 end with video memory, or there is room. */
    {"zb-end", GF_K_PAIR, GF_XF, 0, 0, 0, GF_VC, {0x9e1e0000u, 0x9f040100u, 0x23000001u}},
    {"zb-room", GF_K_PAIR, GF_XF, 0, 0, 0, GF_VC, {0x9e1c0000u, 0x9f040100u, 0x23000001u}},
    /* The buffer starts at x 3800 of the drawing area. */
    {"ln-long", GF_K_LINE, GF_XF, 0, 0, 0, GF_VC, {0x45456f80u, 0x4c00ed80u}},
    {"ln-long-back", GF_K_LINE, GF_XF, 1, 0, 0, GF_VC, {0x45456f80u, 0x4c00ed80u}},
    {"ln-long-slope", GF_K_LINE, GF_XF, 2, 0, 0, GF_VC, {0x45456f80u, 0x4c00ed80u}},
    {"eq-dxt1", GF_K_SPRITE, GF_TEX | GF_BLK, 0, 8, 0, GF_VT, {0}},
    {"eq-dxt3", GF_K_SPRITE, GF_TEX | GF_BLK, 0, 9, 0, GF_VT, {0}},
    {"eq-dxt5", GF_K_SPRITE, GF_TEX | GF_BLK, 0, 10, 0, GF_VT, {0}},
    {"al-eq-dxt1", GF_K_SPRITE, GF_TEX | GF_BLK | GF_WHITE, 0, 8, 0, GF_VT, {0x21000001u, 0xdf00002au}},
};

/* GF_K_BAND: x of the far vertex and of the two left ones, in window-buffer pixels, then the
   clip-space z of the far vertex and of the other two (w is 1). The drawing area is 4096 wide and
   the buffer starts at its x 2016, so 2080 is the first x past it and -2016 its x 0. */
static const float gf_bands[9][4] = {
    {2000.0f, -100.0f, 0.0f, 0.0f}, {2079.0f, -100.0f, 0.0f, 0.0f}, {2080.0f, -100.0f, 0.0f, 0.0f},
    {2200.0f, -100.0f, 0.0f, 0.0f}, {2000.0f, -2100.0f, 0.0f, 0.0f}, {64.0f, 8.0f, -2.0f, 0.0f},
    {64.0f, 8.0f, -2.0f, -2.0f}, {64.0f, 8.0f, 2.0f, 0.0f}, {64.0f, 8.0f, 2.0f, 2.0f},
};

/* GF_K_LINE: x and y of the first and the last point, in window-buffer pixels. */
static const float gf_lines[3][4] = {
    {-3700.0f, 9.5f, 60.0f, 9.5f}, {60.0f, 9.5f, -3700.0f, 9.5f}, {-3700.0f, -64.5f, 60.0f, 10.7f},
};

/* Generated byte `i` of stream `seed`: a fixed integer hash. */
static uint8_t gf_byte(uint32_t seed, uint32_t i)
{
    uint32_t x = seed * 0x9e3779b9u + i * 0x85ebca6bu + 0x165667b1u;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    x *= 0x297a2d39u;
    x ^= x >> 15;
    return (uint8_t)(x >> 24);
}

/* The bytes of the cell's 16x8 texture, whatever its format reads them as, and the CLUT. */
static void gf_bytes(uint32_t seed, uint8_t *out, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        out[i] = gf_byte(seed, i);
    }
}

/* Four DXT blocks whose rows use the indices 0, 1, 2, 3: equal colours, the first smaller, the
   first greater, both zero. The format's 8 alpha bytes, all 0xff, follow the colours. */
static void gf_blocks(uint32_t tfmt, uint8_t *out)
{
    static const uint16_t colours[4][2] = {{0x8410u, 0x8410u}, {0x1234u, 0xe7a1u},
                                           {0xe7a1u, 0x1234u}, {0u, 0u}};
    const uint32_t size = tfmt == 8u ? 8u : 16u;
    memset(out, 0xff, 4u * 16u);
    for (uint32_t k = 0; k < 4u; k++) {
        memset(out + k * size, 0xe4, 4u);
        for (uint32_t b = 0; b < 4u; b++) {
            out[k * size + 4u + b] = (uint8_t)(colours[k][b / 2u] >> (8u * (b & 1u)));
        }
    }
}

static uint32_t gf_dst(const struct gf_cell *c)
{
    return (c->flags & GF_WHITE) != 0u ? 0xffffffffu : 0u;
}

static uint32_t gf_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t gf_put(uint8_t *out, uint32_t at, uint32_t value, uint32_t size)
{
    at = (at + size - 1u) & ~(size - 1u);
    for (uint32_t b = 0; b < size; b++) {
        out[at + b] = (uint8_t)(value >> (8u * b));
    }
    return at + size;
}

/* One vertex of the cell's type at byte `at`; returns the next vertex's offset. u, v are texels
   of the 16x8 texture and x, y pixels of the buffer. In transform mode the viewport maps X to
   32 + 32 X and Y to 16 + 16 Y, and an integer component is a fraction of 128 or 32768. */
static uint32_t gf_vertex(const struct gf_cell *c, uint8_t *out, uint32_t at, float u, float v,
                          uint32_t col, float x, float y, float z)
{
    const uint32_t tc = c->vt & 3u, cf = (c->vt >> 2) & 7u, pf = (c->vt >> 7) & 3u;
    const int xf = (c->flags & GF_XF) != 0u;
    const float uv[2] = {xf ? u / 16.0f : u, xf ? v / 8.0f : v};
    const float pos[3] = {xf ? (x - 32.0f) / 32.0f : x, xf ? (y - 16.0f) / 16.0f : y, z};
    const uint32_t align = tc == 3u || cf == 7u || pf == 3u ? 4u : 2u;
    for (uint32_t k = 0; k < 2u && tc != 0u; k++) {
        at = tc == 3u ? gf_put(out, at, gf_fbits(uv[k]), 4u)
                      : gf_put(out, at, (uint32_t)(uv[k] * (tc == 1u ? 128.0f : 32768.0f)), tc);
    }
    if (cf != 0u) {
        at = gf_put(out, at, col, cf == 7u ? 4u : 2u);
    }
    for (uint32_t k = 0; k < 3u && (c->vt & 0x60u) != 0u; k++) {
        at = gf_put(out, at, gf_fbits(k == 2u ? 1.0f : 0.0f), 4u);     /* towards the viewer */
    }
    for (uint32_t k = 0; k < 3u; k++) {
        const float unit = !xf ? 1.0f : pf == 1u ? 128.0f : 32768.0f;
        at = pf == 3u ? gf_put(out, at, gf_fbits(pos[k]), 4u)
                      : gf_put(out, at, (uint32_t)(int32_t)(pos[k] * unit), pf);
    }
    return (at + align - 1u) & ~(align - 1u);
}

/* Vertex colour k: distinct and opaque. */
static uint32_t gf_col(uint32_t k)
{
    static const uint32_t cols[8] = {0xff0000ffu, 0xff00ff00u, 0xffff0000u, 0xff00ffffu,
                                     0xffff00ffu, 0xffffff00u, 0xff4080c0u, 0xffc08040u};
    return cols[k & 7u];
}

/* The cell's vertices; returns their size in bytes. */
static uint32_t gf_vertices(const struct gf_cell *c, uint8_t *out)
{
    static const float pair[12] = {0.0f, 0.0f, 8.0f, 0.0f, 0.0f, 4.0f,
                                   8.0f, 0.0f, 8.0f, 4.0f, 16.0f, 0.0f};
    static const float strip[12] = {0.0f, 0.0f, 0.0f, 4.0f, 8.0f, 0.0f,
                                    8.0f, 4.0f, 16.0f, 4.0f, 16.0f, 0.0f};
    static const float fan[12] = {0.0f, 2.0f, 0.0f, 0.0f, 16.0f, 0.0f,
                                  16.0f, 4.0f, 0.0f, 4.0f, 8.0f, 4.0f};
    const float x0 = (float)GF_WX, y0 = (float)GF_WY;
    uint32_t at = 0;
    if (c->kind == GF_K_PAIR || c->kind == GF_K_STRIP || c->kind == GF_K_FAN) {
        const float *xy = c->kind == GF_K_PAIR ? pair : c->kind == GF_K_STRIP ? strip : fan;
        for (uint32_t k = 0; k < 6u; k++) {
            const uint32_t col = gf_col(c->kind == GF_K_PAIR ? k / 3u : k);
            at = gf_vertex(c, out, at, 0.0f, 0.0f, col, x0 + xy[2u * k], y0 + xy[2u * k + 1u], 0.0f);
        }
    } else if (c->kind == GF_K_SPRITE) {
        const float v0 = (float)c->arg;
        at = gf_vertex(c, out, at, 0.0f, v0, 0xffffu, x0, y0, 0.0f);
        at = gf_vertex(c, out, at, 16.0f, v0 + 4.0f, 0xffffu, x0 + 16.0f, y0 + 4.0f, 0.0f);
    } else if (c->kind == GF_K_DOTS) {
        for (uint32_t i = 0; i < GF_N; i++) {
            const uint32_t col = gf_byte(20u, 2u * i) | ((uint32_t)gf_byte(20u, 2u * i + 1u) << 8);
            const float x = x0 + (float)(i % GF_WW), y = y0 + (float)(i / GF_WW);
            at = gf_vertex(c, out, at, 0.0f, 0.0f, col, x, y, 0.0f);
            at = gf_vertex(c, out, at, 0.0f, 0.0f, col, x + 1.0f, y + 1.0f, 0.0f);
        }
    } else if (c->kind == GF_K_INDEX) {
        for (uint32_t k = 0; k < 8u; k++) {
            const float x = x0 + 2.0f * (float)k;
            at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(k), x, y0, 0.0f);
            at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(k), x + 2.0f, y0 + 4.0f, 0.0f);
        }
    } else if (c->kind == GF_K_QUAD) {
        static const uint8_t corner[6] = {0u, 1u, 2u, 2u, 1u, 3u};
        for (uint32_t k = 0; k < 6u; k++) {
            const float u = (corner[k] & 1u) != 0u ? 16.0f : 0.0f, v = corner[k] >= 2u ? 4.0f : 0.0f;
            at = gf_vertex(c, out, at, u, v, gf_col(6), x0 + u, y0 + v, 0.0f);
        }
    } else if (c->kind == GF_K_LINE) {
        const float *l = gf_lines[c->arg];
        at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(6), l[0], l[1], 0.0f);
        at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(6), l[2], l[3], 0.0f);
    } else {
        const float *b = gf_bands[c->arg];
        at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(0), b[1], -100.0f, b[3]);
        at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(1), b[0], -100.0f, b[2]);
        at = gf_vertex(c, out, at, 0.0f, 0.0f, gf_col(2), b[1], 1000.0f, b[3]);
    }
    return at;
}

/* Five of the eight columns, out of order, as 8-bit or 16-bit indices from the form's offset. */
static uint32_t gf_index_offset(const struct gf_cell *c)
{
    return c->arg == GF_I_8ODD ? 1u : c->arg == GF_I_16ODD ? 2u : 0u;
}

static void gf_indices(const struct gf_cell *c, uint8_t *out)
{
    static const uint8_t column[5] = {3u, 0u, 7u, 1u, 6u};
    const uint32_t size = c->arg == GF_I_16 || c->arg == GF_I_16ODD ? 2u : 1u;
    uint32_t at = gf_index_offset(c);
    memset(out, 0, GF_IDX_BYTES);
    for (uint32_t k = 0; k < 5u; k++) {
        at = gf_put(out, at, 2u * column[k], size);
        at = gf_put(out, at, 2u * column[k] + 1u, size);
    }
}

/* The cell's display list for its vertices, indices, texture and CLUT at these physical
   addresses; returns the word count. Every state the draw reads is set. */
static uint32_t gf_list(const struct gf_cell *c, uint32_t vtx, uint32_t idx, uint32_t tex,
                        uint32_t clut, uint32_t *out)
{
    static const uint8_t off_units[13] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u, 0x22u,
                                          0x23u, 0x24u, 0x25u, 0x26u, 0x27u, 0x28u};
    const uint32_t full = (GF_STRIDE - 1u) | ((GF_ROWS - 1u) << 10);
    const uint32_t type = (c->flags & GF_XF) != 0u ? c->vt : c->vt | 0x00800000u;
    uint32_t n = 0;
#define GF_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
#define GF_BASE(address) GF_W(0x10, ((address) >> 8) & 0x000f0000u)
    GF_W(0x13, 0);              /* address offset 0 */
    GF_W(0x9c, GF_FB_OFFSET);
    GF_W(0x9d, GF_STRIDE);
    GF_W(0xd2, 3);
    GF_W(0x9e, GF_ZB_OFFSET);
    GF_W(0x9f, GF_STRIDE);
    GF_W(0x15, 0);
    GF_W(0x16, full);
    GF_W(0xd4, 0);
    GF_W(0xd5, full);
    GF_W(0xd6, 0);
    GF_W(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 13u; i++) {
        GF_W(off_units[i], 0);
    }
    GF_W(0x9b, 0);
    GF_W(0x50, 0);              /* flat shading */
    GF_W(0xd3, 0);              /* clear mode off */
    GF_W(0xe7, 1);              /* depth writes off */
    GF_W(0xe8, 0);
    GF_W(0xe9, 0);
    GF_W(0xdb, 0x00ff0001u);    /* alpha test ALWAYS */
    GF_W(0xd8, 1);              /* colour test ALWAYS */
    GF_W(0xdc, 0x00ff0001u);    /* stencil test ALWAYS */
    GF_W(0xdd, 0);              /* KEEP, KEEP, KEEP */
    GF_W(0xde, 1);              /* depth test ALWAYS */
    GF_W(0xe0, 0);
    GF_W(0xe1, 0);
    GF_W(0xe6, 3);              /* logic op COPY */
    GF_W(0x1e, (c->flags & GF_TEX) != 0u);
    if ((c->flags & GF_TEX) != 0u) {
        GF_W(0xc0, 0);          /* UV mapping */
        GF_W(0xc2, 0);          /* linear layout, one level */
        GF_W(0xc3, c->tfmt);
        GF_W(0xa0, tex);
        GF_W(0xa8, ((tex >> 8) & 0x000f0000u) | (c->tfmt == 4u ? 32u : 16u));
        GF_W(0xb8, (3u << 8) | 4u);     /* 16x8 */
        GF_W(0xc6, 0);          /* nearest */
        GF_W(0xc7, 0x101u);     /* clamp u and v */
        GF_W(0xc8, 0);
        GF_W(0xc9, 0x103u);     /* REPLACE, RGBA */
        GF_W(0xca, 0);
        GF_W(0x48, gf_fbits(1.0f) >> 8);
        GF_W(0x49, gf_fbits(1.0f) >> 8);
        GF_W(0x4a, 0);
        GF_W(0x4b, 0);
        GF_W(0xb0, clut);
        GF_W(0xb1, (clut >> 8) & 0x000f0000u);
        GF_W(0xc5, 0x00ff03u);  /* 8888 entries, mask 0xff */
        GF_W(0xc4, GF_CLUT_BYTES / 32u);
        GF_W(0xcb, 0);          /* texture flush */
    }
    if ((c->flags & GF_XF) != 0u) {
        /* Identity world, view and projection; the viewport of PSP-GE-RASTER-001's transform
           cells, with the buffer at x 2016, y 2032 of the drawing area. */
        const int zmap = (c->flags & GF_ZMAP) != 0u;
        for (uint32_t m = 0; m < 3u; m++) {
            const uint32_t columns = m == 2u ? 4u : 3u;
            GF_W(0x3a + 2u * m, 0);
            for (uint32_t i = 0; i < 4u * columns; i++) {
                const int one = i % columns == i / columns;
                GF_W(0x3b + 2u * m, one ? gf_fbits(1.0f) >> 8 : 0u);
            }
        }
        GF_W(0x42, gf_fbits(32.0f) >> 8);
        GF_W(0x43, gf_fbits(16.0f) >> 8);
        GF_W(0x44, zmap ? gf_fbits(32767.5f) >> 8 : 0u);
        GF_W(0x45, gf_fbits(2048.0f) >> 8);
        GF_W(0x46, gf_fbits(2048.0f) >> 8);
        GF_W(0x47, gf_fbits(zmap ? 32767.5f : 32768.0f) >> 8);
        GF_W(0x4c, (2048u - 32u) << 4);
        GF_W(0x4d, (2048u - 16u) << 4);
    } else {
        GF_W(0x4c, 0);
        GF_W(0x4d, 0);
    }
    if ((c->flags & GF_LIT) != 0u) {
        GF_W(0x17, 1);
        GF_W(0x18, 0);          /* lamp 0, the only one used, is off until the cell sets it */
        GF_W(0x19, 0);
        GF_W(0x1a, 0);
        GF_W(0x1b, 0);
        for (uint32_t i = 0x53u; i <= 0x57u; i++) {
            GF_W(i, 0);         /* no colour from the vertex; no material colours */
        }
        GF_W(0x58, 0xffu);
        GF_W(0x5b, gf_fbits(1.0f) >> 8);
        GF_W(0x5c, 0);
        GF_W(0x5d, 0xffu);
        GF_W(0x5e, 0);
        GF_W(0x5f, 0);          /* directional, diffuse only */
        GF_W(0x63, 0);
        GF_W(0x64, 0);
        GF_W(0x65, gf_fbits(1.0f) >> 8);
        GF_W(0x8f, 0);
        GF_W(0x90, 0xffffffu);
        GF_W(0x91, 0xffffffu);
    }
    for (uint32_t i = 0; i < 8u && c->w[i] != 0u; i++) {
        out[n++] = c->w[i];
    }
    GF_BASE(vtx);
    GF_W(0x01, vtx);
    GF_W(0x12, type);
    if (c->kind == GF_K_INDEX) {
        const uint32_t wide = c->arg == GF_I_16 || c->arg == GF_I_16ODD;
        const uint32_t at = idx + gf_index_offset(c);
        if (c->arg != GF_I_NONETWICE) {
            GF_BASE(at);
            GF_W(0x02, at);
            GF_W(0x12, type | (wide ? 0x1000u : 0x800u));
        }
        if (c->arg == GF_I_8TWICE || c->arg == GF_I_NONETWICE) {
            GF_W(0x04, (6u << 16) | 4u);        /* two columns, then three more */
            GF_W(0x04, (6u << 16) | 6u);
        } else if (c->arg == GF_I_8THENNONE) {
            GF_W(0x04, (6u << 16) | 4u);        /* two indexed columns, then two in order */
            GF_W(0x12, type);
            GF_W(0x04, (6u << 16) | 4u);
        } else {
            GF_W(0x04, (6u << 16) | 10u);
        }
    } else if (c->kind == GF_K_PAIR) {
        GF_W(0x04, (3u << 16) | 6u);
    } else if (c->kind == GF_K_STRIP) {
        GF_W(0x04, (4u << 16) | 6u);
    } else if (c->kind == GF_K_FAN) {
        GF_W(0x04, (5u << 16) | 6u);
    } else if (c->kind == GF_K_BAND) {
        GF_W(0x04, (3u << 16) | 3u);
    } else if (c->kind == GF_K_QUAD) {
        GF_W(0x04, (3u << 16) | 6u);
    } else if (c->kind == GF_K_LINE) {
        GF_W(0x04, (1u << 16) | 2u);
    } else {
        GF_W(0x04, (6u << 16) | (c->kind == GF_K_DOTS ? 2u * GF_N : 2u));
    }
    GF_W(0x0f, 0);
    GF_W(0x0c, 0);
#undef GF_BASE
#undef GF_W
    return n;
}

/* FNV-1a 64 over the window's 64 result words, each little-endian. */
static uint64_t gf_digest(const uint32_t *px)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GF_N; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            h ^= (px[i] >> (8u * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}
/* ==== end of the GE family cells ==== */

#define GF_WAIT_POLLS 5000u         /* 5000 x 100 us: a half-second bound per draw */
#define GF_WAIT_POLL_US 100u
#define GF_BLOCK_WORDS (GF_STRIDE * GF_ROWS)
#define GF_GUARD_WORDS 512u         /* the 2 KiB after the block: one row of an XMB frame buffer */
#define GF_SAVE_WORDS (GF_BLOCK_WORDS + GF_GUARD_WORDS)
#define GF_ATTEMPTS 40u

static uint32_t s_gf_list[GF_LIST_WORDS] __attribute__((aligned(64)));
static uint8_t s_gf_vtx[GF_VTX_BYTES] __attribute__((aligned(64)));
static uint8_t s_gf_tex[GF_TEX_BYTES] __attribute__((aligned(64)));
static uint8_t s_gf_clut[GF_CLUT_BYTES] __attribute__((aligned(64)));
static uint32_t s_gf_save[GF_SAVE_WORDS];
static PspGeContext s_gf_ctx;

static uint32_t gf_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

/* The uncached mirror of the 8 KiB colour block at VRAM offset GF_FB_OFFSET. */
static volatile uint32_t *gf_fb(void)
{
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    return (volatile uint32_t *)(uintptr_t)((vram | 0x40000000u) + GF_FB_OFFSET);
}

#if PSP_ORACLE_CASE == GE_CASE_FAMILY

static uint8_t s_gf_idx[GF_IDX_BYTES] __attribute__((aligned(64)));
static uint32_t s_gf_win[GF_N];

/* What one draw of a cell gave. */
struct gf_result {
    int qid, list_state, draw_state, idle, reset_rc;
    uint32_t elapsed, words;
    uint32_t outside;           /* pixels of the block outside the window that are not 0 */
    uint32_t box_min, box_max;  /* the smallest and largest x and y among them, y << 16 | x */
    uint32_t guard;             /* guard words that are not 0 */
};

/* One draw: clear the block and the guard, write the window's contents, queue the list with a GE
   context (the GE driver puts the GE state back after it), wait (bounded) and read back. */
static void gf_attempt(const struct gf_cell *c, uint32_t words, struct gf_result *r)
{
    volatile uint32_t *fb = gf_fb();
    memset(r, 0, sizeof(*r));
    r->words = words;
    for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
        fb[i] = 0u;
    }
    for (uint32_t i = 0; i < GF_N; i++) {
        fb[(GF_WY + i / GF_WW) * GF_STRIDE + GF_WX + i % GF_WW] = gf_dst(c);
    }
    __asm__ volatile("sync" ::: "memory");
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_gf_ctx;
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    r->qid = sceGeListEnQueue(s_gf_list, NULL, -1, &args);
    for (unsigned i = 0; i < GF_WAIT_POLLS; i++) {
        r->list_state = r->qid >= 0 ? sceGeListSync(r->qid, 1) : r->qid;
        r->draw_state = sceGeDrawSync(1);
        r->idle = r->draw_state == PSP_GE_LIST_DONE;
        if (r->idle) {
            break;
        }
        sceKernelDelayThread(GF_WAIT_POLL_US);
    }
    r->elapsed = sceKernelGetSystemTimeLow() - t0;
    if (!r->idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        r->reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GF_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GF_WAIT_POLL_US);
        }
    }
    uint32_t x0 = 0xffffu, y0 = 0xffffu, x1 = 0u, y1 = 0u;
    for (uint32_t i = 0; i < GF_BLOCK_WORDS; i++) {
        const uint32_t bx = i % GF_STRIDE, by = i / GF_STRIDE, px = fb[i];
        if (bx - GF_WX < GF_WW && by - GF_WY < GF_WH) {
            s_gf_win[(by - GF_WY) * GF_WW + bx - GF_WX] = px;
        } else if (px != 0u) {
            r->outside++;
            x0 = bx < x0 ? bx : x0;
            y0 = by < y0 ? by : y0;
            x1 = bx > x1 ? bx : x1;
            y1 = by > y1 ? by : y1;
        }
    }
    r->box_min = (y0 << 16) | x0;
    r->box_max = (y1 << 16) | x1;
    for (uint32_t i = GF_BLOCK_WORDS; i < GF_SAVE_WORDS; i++) {
        r->guard += fb[i] != 0u;
    }
}

/* One cell, then its records: `<cell>-draw` (the GE wait outcome, the list length, the window
   digest, the pixels outside the window and their bounds, the draws made and the guard words
   found written) and one `<cell>-rN` record per window row. The XMB draws its own frames into
   the frame buffer the block lies in: a frame between the clear and the read-back also writes the
   guard, which no cell can reach, so such a draw is thrown away and the cell drawn again.
   Returns 0 when a list did not end, so that no later cell reuses memory it may still read. */
static int gf_draw(const struct gf_cell *c)
{
    static char row[48];
    struct gf_result r;
    uint32_t attempts = 0u;
    hle_step(c->name);
    (void)gf_vertices(c, s_gf_vtx);
    if (c->kind == GF_K_INDEX) {
        gf_indices(c, s_gf_idx);
    }
    gf_bytes(c->seed, s_gf_tex, GF_TEX_BYTES);
    if ((c->flags & GF_BLK) != 0u) {
        gf_blocks(c->tfmt, s_gf_tex);
    }
    const uint32_t words = gf_list(c, gf_phys(s_gf_vtx), gf_phys(s_gf_idx), gf_phys(s_gf_tex),
                                   gf_phys(s_gf_clut), s_gf_list);
    do {
        gf_attempt(c, words, &r);
        attempts++;
    } while (r.idle && r.guard != 0u && attempts < GF_ATTEMPTS);
    const uint64_t digest = gf_digest(s_gf_win);
    const uint32_t draw[14] = {(uint32_t)r.qid, (uint32_t)r.list_state, (uint32_t)r.draw_state,
                               r.elapsed, (uint32_t)r.idle, (uint32_t)r.reset_rc, r.words,
                               (uint32_t)digest, (uint32_t)(digest >> 32), r.outside, r.box_min,
                               r.box_max, attempts, r.guard};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, !r.idle ? "TIMEOUT" : r.qid < 0 || r.guard != 0u ? "FAIL" : "PASS",
               (uint32_t)r.qid, draw, 14);
    for (uint32_t y = 0; y < GF_WH; y++) {
        snprintf(row, sizeof(row), "%s-r%u", c->name, (unsigned int)y);
        hle_record(row, "PASS", y, &s_gf_win[y * GF_WW], GF_WW);
    }
    return r.idle;
}

static int hle_run(void)
{
    volatile uint32_t *fb = gf_fb();
    hle_step("vram-save");
    for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
        s_gf_save[i] = fb[i];
    }
    gf_bytes(30u, s_gf_clut, GF_CLUT_BYTES);
    int going = 1;
    for (uint32_t i = 0; i < GF_CELL_COUNT && going; i++) {
        going = gf_draw(&gf_cells[i]);
    }
    hle_step("vram-restore");
    /* An XMB frame between the copy and the check changes the block, as in gf_draw. */
    uint32_t mismatches = 1u;
    for (uint32_t attempt = 0; attempt < GF_ATTEMPTS && mismatches != 0u; attempt++) {
        for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
            fb[i] = s_gf_save[i];
        }
        __asm__ volatile("sync" ::: "memory");
        mismatches = 0u;
        for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
            mismatches += fb[i] != s_gf_save[i];
        }
    }
    const uint32_t restore[2] = {GF_SAVE_WORDS, mismatches};
    hle_record("vram-restore", mismatches == 0u ? "PASS" : "FAIL", 0, restore, 2);
    return going;
}

#else /* GE_CASE_FAMILY_EDGES */

/* ==== GE family edge cells (PSP-GE-FAMILY-002, #2808) ====
 * Carried byte for byte by tests/fixtures/psp_oracle/probe_ge_sample.c (CASE=ge-family-edges) and
 * tests/native/hle_thread_selftest.c, like the GE family cells above, whose base state, vertex writer,
 * texture and 64x32 colour buffer it uses. The result is the whole buffer, which holds 0 before the list
 * runs. The questions the first 95 cells left open: at which columns a long sloped line changes its row
 * (#5777), what a drawing region that does not start at 0 does to a draw and which corner's colour a flat
 * triangle keeps where the near or the far plane cuts it (#5717), and what a PRIM of type 7, which goes
 * on with the last primitive, makes of the vertices before it when the state between the two changed
 * (#5776). */

enum { G2_LINE, G2_REGION, G2_CUT, G2_NEXT, G2_SNAP };

/* arg: the g2_lines row; what a region cell draws (0 the textured 16x4 sprite of the first cells, 1 a
   sprite of one colour over the buffer, 2 a triangle in transform mode); the corners past the plane (bits
   0..2, bit 3: the far plane); the G2_N_* form. w: a command word after the base state, 0 for none. */
struct g2_cell {
    const char *name;
    uint8_t kind, arg;
    uint32_t w;
};

/* PLAIN to SHADE: a strip of four vertices, one state change, two more by type 7. */
enum { G2_N_PLAIN, G2_N_WORLD, G2_N_VIEW, G2_N_CENTRE, G2_N_OFFSET, G2_N_SHADE,
       G2_N_TSCALE,                        /* textured: the texture scale changes */
       G2_N_FORMAT,                        /* the last two vertices have 565 colours */
       G2_N_TWICE,                         /* two PRIMs of type 7 with one vertex each */
       G2_N_TRIS, G2_N_FAN, G2_N_LINES, G2_N_SPRITE, G2_N_SPRITE_WORLD,
       G2_N_LIST,                          /* the type 7 is the first PRIM of a second list */
       G2_N_TO_THROUGH, G2_N_TO_XF };

#define G2_CELL_COUNT 78u
static const struct g2_cell g2_cells[G2_CELL_COUNT] = {
    {"ls-3760-up", G2_LINE, 0, 0}, {"ls-3760-up-b", G2_LINE, 1, 0},
    {"ls-1860-up", G2_LINE, 2, 0}, {"ls-1860-up-b", G2_LINE, 3, 0},
    {"ls-960-up", G2_LINE, 4, 0}, {"ls-960-up-b", G2_LINE, 5, 0},
    {"ls-360-up", G2_LINE, 6, 0}, {"ls-360-up-b", G2_LINE, 7, 0},
    {"ls-120-up", G2_LINE, 8, 0}, {"ls-120-up-b", G2_LINE, 9, 0},
    {"ls-3760-dn", G2_LINE, 10, 0}, {"ls-3760-dn-b", G2_LINE, 11, 0},
    {"ls-58-up", G2_LINE, 12, 0}, {"ls-58-up-b", G2_LINE, 13, 0},
    {"ls-steep", G2_LINE, 14, 0}, {"ls-steep-b", G2_LINE, 15, 0},
    {"ls-steep-long", G2_LINE, 16, 0}, {"ls-steep-long-b", G2_LINE, 17, 0},
    {"lg-64", G2_LINE, 18, 0}, {"lg-96", G2_LINE, 19, 0}, {"lg-128", G2_LINE, 20, 0},
    {"lg-200", G2_LINE, 21, 0}, {"lg-256", G2_LINE, 22, 0}, {"lg-500", G2_LINE, 23, 0},
    {"lg-512", G2_LINE, 24, 0}, {"lg-1000", G2_LINE, 25, 0}, {"lg-1024", G2_LINE, 26, 0},
    {"lg-1500", G2_LINE, 27, 0}, {"lg-2000", G2_LINE, 28, 0}, {"lg-2048", G2_LINE, 29, 0},
    {"lg-3000", G2_LINE, 30, 0}, {"lg-3600", G2_LINE, 31, 0}, {"lg-3700", G2_LINE, 32, 0},
    {"rs-spr-0-0", G2_REGION, 0, 0x15000000u}, {"rs-spr-1-0", G2_REGION, 0, 0x15000001u},
    {"rs-spr-0-1", G2_REGION, 0, 0x15000400u}, {"rs-spr-8-0", G2_REGION, 0, 0x15000008u},
    {"rs-spr-0-4", G2_REGION, 0, 0x15001000u}, {"rs-spr-19-9", G2_REGION, 0, 0x15002413u},
    {"rs-spr-24-0", G2_REGION, 0, 0x15000018u}, {"rs-spr-0-10", G2_REGION, 0, 0x15002800u},
    {"rs-spr-17-0", G2_REGION, 0, 0x15000011u}, {"rs-spr-18-0", G2_REGION, 0, 0x15000012u},
    {"rs-spr-19-0", G2_REGION, 0, 0x15000013u},
    {"rs-full-8-0", G2_REGION, 1, 0x15000008u}, {"rs-full-0-4", G2_REGION, 1, 0x15001000u},
    {"rs-full-16-8", G2_REGION, 1, 0x15002010u}, {"rs-tri-0-0", G2_REGION, 2, 0x15000000u},
    {"rs-tri-19-9", G2_REGION, 2, 0x15002413u},
    {"cut-n-a", G2_CUT, 1, 0x1c000001u}, {"cut-n-b", G2_CUT, 2, 0x1c000001u},
    {"cut-n-c", G2_CUT, 4, 0x1c000001u}, {"cut-n-ab", G2_CUT, 3, 0x1c000001u},
    {"cut-n-bc", G2_CUT, 6, 0x1c000001u}, {"cut-n-ca", G2_CUT, 5, 0x1c000001u},
    {"cut-f-a", G2_CUT, 9, 0x1c000001u}, {"cut-f-b", G2_CUT, 10, 0x1c000001u},
    {"cut-f-c", G2_CUT, 12, 0x1c000001u}, {"cut-f-ab", G2_CUT, 11, 0x1c000001u},
    {"cut-f-bc", G2_CUT, 14, 0x1c000001u}, {"cut-f-ca", G2_CUT, 13, 0x1c000001u},
    {"nx-plain", G2_NEXT, G2_N_PLAIN, 0}, {"nx-world", G2_NEXT, G2_N_WORLD, 0},
    {"nx-view", G2_NEXT, G2_N_VIEW, 0}, {"nx-centre", G2_NEXT, G2_N_CENTRE, 0},
    {"nx-offset", G2_NEXT, G2_N_OFFSET, 0}, {"nx-shade", G2_NEXT, G2_N_SHADE, 0},
    {"nx-tscale", G2_NEXT, G2_N_TSCALE, 0}, {"nx-format", G2_NEXT, G2_N_FORMAT, 0},
    {"nx-twice", G2_NEXT, G2_N_TWICE, 0}, {"nx-tris", G2_NEXT, G2_N_TRIS, 0},
    {"nx-fan", G2_NEXT, G2_N_FAN, 0}, {"nx-lines", G2_NEXT, G2_N_LINES, 0},
    {"nx-sprite", G2_NEXT, G2_N_SPRITE, 0}, {"nx-sprite-world", G2_NEXT, G2_N_SPRITE_WORLD, 0},
    {"nx-list", G2_NEXT, G2_N_LIST, 0}, {"nx-to-through", G2_NEXT, G2_N_TO_THROUGH, 0},
    {"nx-to-xf", G2_NEXT, G2_N_TO_XF, 0},
};

/* PSP-GE-FAMILY-003 (CASE=ge-corner-grid): where a corner that is no whole sixteenth of a pixel goes. Each
   cell draws 16 rectangles whose left or top edge lies (i - 8) / 64 of a pixel past a pixel's centre, i = 0
   to 15: the pixel is lit while the corner's rounded place is not past its centre. In the sn-end-* cells it
   is the right or bottom edge, and the pixel is lit once that is past its centre. arg: bit 0 through mode,
   bit 1 sprites instead of triangles, bit 2 the top edge, bit 3 the far side of the viewport's centre (x 32,
   y 16), bit 4 a negative viewport scale, bits 5 and 6 the viewport's centre at 1000 or 3000 (else 2048), bit 7 the end
   edge. */
#define G3_CELL_COUNT 48u
static const struct g2_cell g3_cells[G3_CELL_COUNT] = {
    {"sn-tri-xf-x-lo", G2_SNAP, 0, 0}, {"sn-tri-xf-x-hi", G2_SNAP, 8, 0},
    {"sn-tri-xf-y-lo", G2_SNAP, 4, 0}, {"sn-tri-xf-y-hi", G2_SNAP, 12, 0},
    {"sn-tri-thr-x-lo", G2_SNAP, 1, 0}, {"sn-tri-thr-x-hi", G2_SNAP, 9, 0},
    {"sn-tri-thr-y-lo", G2_SNAP, 5, 0}, {"sn-tri-thr-y-hi", G2_SNAP, 13, 0},
    {"sn-spr-xf-x-lo", G2_SNAP, 2, 0}, {"sn-spr-xf-x-hi", G2_SNAP, 10, 0},
    {"sn-spr-xf-y-lo", G2_SNAP, 6, 0}, {"sn-spr-xf-y-hi", G2_SNAP, 14, 0},
    {"sn-spr-thr-x-lo", G2_SNAP, 3, 0}, {"sn-spr-thr-x-hi", G2_SNAP, 11, 0},
    {"sn-spr-thr-y-lo", G2_SNAP, 7, 0}, {"sn-spr-thr-y-hi", G2_SNAP, 15, 0},
    {"sn-tri-neg-x-lo", G2_SNAP, 16, 0}, {"sn-tri-neg-x-hi", G2_SNAP, 24, 0},
    {"sn-tri-neg-y-lo", G2_SNAP, 20, 0}, {"sn-tri-neg-y-hi", G2_SNAP, 28, 0},
    {"sn-tri-c1000-x-lo", G2_SNAP, 32, 0}, {"sn-tri-c1000-x-hi", G2_SNAP, 40, 0},
    {"sn-tri-c3000-x-lo", G2_SNAP, 64, 0}, {"sn-tri-c3000-x-hi", G2_SNAP, 72, 0},
    {"sn-end-tri-xf-x-lo", G2_SNAP, 128, 0}, {"sn-end-tri-xf-x-hi", G2_SNAP, 136, 0},
    {"sn-end-tri-xf-y-lo", G2_SNAP, 132, 0}, {"sn-end-tri-xf-y-hi", G2_SNAP, 140, 0},
    {"sn-end-tri-thr-x-lo", G2_SNAP, 129, 0}, {"sn-end-tri-thr-x-hi", G2_SNAP, 137, 0},
    {"sn-end-tri-thr-y-lo", G2_SNAP, 133, 0}, {"sn-end-tri-thr-y-hi", G2_SNAP, 141, 0},
    {"sn-end-spr-xf-x-lo", G2_SNAP, 130, 0}, {"sn-end-spr-xf-x-hi", G2_SNAP, 138, 0},
    {"sn-end-spr-xf-y-lo", G2_SNAP, 134, 0}, {"sn-end-spr-xf-y-hi", G2_SNAP, 142, 0},
    {"sn-end-spr-thr-x-lo", G2_SNAP, 131, 0}, {"sn-end-spr-thr-x-hi", G2_SNAP, 139, 0},
    {"sn-end-spr-thr-y-lo", G2_SNAP, 135, 0}, {"sn-end-spr-thr-y-hi", G2_SNAP, 143, 0},
    {"sn-spr-neg-x-lo", G2_SNAP, 18, 0}, {"sn-spr-neg-x-hi", G2_SNAP, 26, 0},
    {"sn-spr-c1000-x-lo", G2_SNAP, 34, 0}, {"sn-spr-c1000-x-hi", G2_SNAP, 42, 0},
    {"sn-end-spr-neg-x-lo", G2_SNAP, 146, 0}, {"sn-end-spr-neg-x-hi", G2_SNAP, 154, 0},
    {"sn-end-spr-c1000-x-lo", G2_SNAP, 162, 0}, {"sn-end-spr-c1000-x-hi", G2_SNAP, 170, 0},
};

/* x and y of both ends, in buffer pixels. Of the first 18, each odd row is the row before it from the
   other end; the first is the first cells' ln-long-slope. The others (lg-*) are 64 to 3700 pixels long
   with a slope of about 0.29 and whole pixels at both ends, so that no rounding of the ends shows. */
static const float g2_lines[33][4] = {
    {-3700.0f, -64.5f, 60.0f, 10.7f}, {60.0f, 10.7f, -3700.0f, -64.5f},
    {-1800.0f, -64.5f, 60.0f, 20.3f}, {60.0f, 20.3f, -1800.0f, -64.5f},
    {-900.0f, -40.2f, 60.0f, 25.4f}, {60.0f, 25.4f, -900.0f, -40.2f},
    {-300.0f, -20.6f, 60.0f, 27.1f}, {60.0f, 27.1f, -300.0f, -20.6f},
    {-60.0f, 1.3f, 60.0f, 29.8f}, {60.0f, 29.8f, -60.0f, 1.3f},
    {-3700.0f, 164.5f, 60.0f, 4.2f}, {60.0f, 4.2f, -3700.0f, 164.5f},
    {2.0f, 3.3f, 60.0f, 28.6f}, {60.0f, 28.6f, 2.0f, 3.3f},
    {10.3f, -100.0f, 50.9f, 30.0f}, {50.9f, 30.0f, 10.3f, -100.0f},
    {-60.4f, -1900.0f, 40.2f, 30.0f}, {40.2f, 30.0f, -60.4f, -1900.0f},
    {-4.0f, 5.0f, 60.0f, 24.0f}, {-36.0f, -3.0f, 60.0f, 24.0f}, {-68.0f, -13.0f, 60.0f, 24.0f},
    {-140.0f, -33.0f, 60.0f, 24.0f}, {-196.0f, -51.0f, 60.0f, 24.0f},
    {-440.0f, -121.0f, 60.0f, 24.0f}, {-452.0f, -125.0f, 60.0f, 24.0f},
    {-940.0f, -267.0f, 60.0f, 24.0f}, {-964.0f, -273.0f, 60.0f, 24.0f},
    {-1440.0f, -411.0f, 60.0f, 24.0f}, {-1940.0f, -557.0f, 60.0f, 24.0f},
    {-1988.0f, -569.0f, 60.0f, 24.0f}, {-2940.0f, -845.0f, 60.0f, 24.0f},
    {-3540.0f, -1021.0f, 60.0f, 24.0f}, {-3640.0f, -1049.0f, 60.0f, 24.0f},
};

/* The first cells' row whose base state the cell uses: transform mode, textured, the vertex type. Both
   cells that change the mode start from transform mode, so that its matrices and viewport are set. */
static struct gf_cell g2_base(const struct g2_cell *c)
{
    struct gf_cell b = {"", GF_K_PAIR, GF_XF, 0, 0, 0, GF_VC, {0}};
    if ((c->kind == G2_REGION && c->arg == 0u) || (c->kind == G2_NEXT && c->arg == G2_N_TSCALE)) {
        b.flags = c->kind == G2_REGION ? GF_TEX : GF_XF | GF_TEX;
        b.tfmt = 3;
        b.seed = 1;
        b.vt = GF_VT;
    } else if ((c->kind == G2_REGION && c->arg == 1u) || (c->kind == G2_SNAP && (c->arg & 1u) != 0u)) {
        b.flags = 0;
    }
    if (c->kind == G2_LINE) {
        b.w[0] = 0x45456f80u;            /* the buffer starts at x 3800 of the drawing area */
        b.w[1] = 0x4c00ed80u;
    } else if (c->kind == G2_SNAP) {
        uint32_t n = 0;
        if ((c->arg & 16u) != 0u) {      /* the scale of the tested axis: -32 or -16 */
            b.w[n++] = (c->arg & 4u) != 0u ? 0x43c18000u : 0x42c20000u;
        }
        if ((c->arg & 96u) != 0u) {      /* the centre's x, and the offset that keeps the buffer in place */
            const uint32_t centre = (c->arg & 32u) != 0u ? 1000u : 3000u;
            b.w[n++] = 0x45000000u | (gf_fbits((float)centre) >> 8);
            b.w[n++] = 0x4c000000u | ((centre - 32u) << 4);
        }
    } else {
        b.w[0] = c->w;
    }
    return b;
}

/* The six corners of a G2_NEXT cell: a strip of columns 4, 20 and 36, rows 4 and 20. */
static const float g2_corners[12] = {4.0f, 4.0f, 4.0f, 20.0f, 20.0f, 4.0f,
                                     20.0f, 20.0f, 36.0f, 4.0f, 36.0f, 20.0f};
#define G2_ALT 512u                     /* where the second form of those vertices starts */

/* The vertices of the cell; returns the size of one. */
static uint32_t g2_vertices(const struct g2_cell *c, uint8_t *out)
{
    const struct gf_cell b = g2_base(c);
    uint32_t at = 0, size = 0;
    if (c->kind == G2_SNAP) {
        const int down = (c->arg & 4u) != 0u, high = (c->arg & 8u) != 0u, neg = (c->arg & 16u) != 0u;
        for (uint32_t i = 0; i < 16u; i++) {
            const float edge = (down ? high ? 20.5f : 4.5f : high ? 44.5f : 12.5f) + ((float)i - 8.0f) / 64.0f;
            const int end = (c->arg & 128u) != 0u;
            const float whole = end ? down ? high ? 18.0f : 2.0f : high ? 38.0f : 6.0f
                                    : down ? high ? 26.0f : 10.0f : high ? 52.0f : 20.0f;
            const float x0 = down ? 4.0f * (float)i : end ? whole : edge;
            const float y0 = !down ? 2.0f * (float)i : end ? whole : edge;
            const float x1 = down ? x0 + 4.0f : end ? edge : whole, y1 = !down ? y0 + 2.0f : end ? edge : whole;
            static const uint8_t corner[8] = {0u, 1u, 2u, 2u, 1u, 3u, 0u, 3u};
            const uint32_t first = (c->arg & 2u) != 0u ? 6u : 0u, last = first != 0u ? 8u : 6u;
            for (uint32_t k = first; k < last; k++) {
                const float x = (corner[k] & 1u) != 0u ? x1 : x0, y = corner[k] >= 2u ? y1 : y0;
                at = gf_vertex(&b, out, at, 0.0f, 0.0f, gf_col(6), neg && !down ? 64.0f - x : x,
                               neg && down ? 32.0f - y : y, 0.0f);
                size = size == 0u ? at : size;
            }
        }
    } else if (c->kind == G2_LINE) {
        const float *l = g2_lines[c->arg];
        size = gf_vertex(&b, out, 0, 0.0f, 0.0f, gf_col(6), l[0], l[1], 0.0f);
        (void)gf_vertex(&b, out, size, 0.0f, 0.0f, gf_col(6), l[2], l[3], 0.0f);
    } else if (c->kind == G2_REGION && c->arg < 2u) {
        const int all = c->arg == 1u;
        size = gf_vertex(&b, out, 0, 0.0f, 0.0f, gf_col(6), all ? 0.0f : 16.0f, all ? 0.0f : 8.0f, 0.0f);
        (void)gf_vertex(&b, out, size, 16.0f, 4.0f, gf_col(6), all ? 64.0f : 32.0f, all ? 32.0f : 12.0f,
                        0.0f);
    } else if (c->kind != G2_NEXT) {
        static const float xy[6] = {2.0f, 2.0f, 60.0f, 2.0f, 2.0f, 30.0f};
        const uint32_t past = c->kind == G2_CUT ? c->arg : 0u;
        for (uint32_t k = 0; k < 3u; k++) {
            const float z = ((past >> k) & 1u) == 0u ? 0.0f : (past & 8u) != 0u ? 2.0f : -2.0f;
            at = gf_vertex(&b, out, at, 0.0f, 0.0f, gf_col(k), xy[2u * k], xy[2u * k + 1u], z);
            size = k == 0u ? at : size;
        }
    } else {
        struct gf_cell own = b, alt = b;
        if (c->arg == G2_N_FORMAT) {
            alt.vt = 0x190u;             /* 565 colour, float position */
        } else if (c->arg == G2_N_TO_THROUGH) {
            alt.flags = 0;
        } else if (c->arg == G2_N_TO_XF) {
            own.flags = 0;
        }
        for (uint32_t k = 0; k < 6u; k++) {
            const float x = g2_corners[2u * k], y = g2_corners[2u * k + 1u];
            at = gf_vertex(&own, out, at, (x - 4.0f) / 2.0f, (y - 4.0f) / 2.0f, gf_col(k), x, y, 0.0f);
            size = k == 0u ? at : size;
        }
        at = G2_ALT;
        for (uint32_t k = 0; k < 6u; k++) {
            const uint32_t col = c->arg == G2_N_FORMAT ? 0x8410u : gf_col(k);
            at = gf_vertex(&alt, out, at, 0.0f, 0.0f, col, g2_corners[2u * k], g2_corners[2u * k + 1u], 0.0f);
        }
    }
    return size;
}

/* Display list `part` (0 or 1) of the cell for its vertices, texture and CLUT at these physical
   addresses; returns the word count, 0 when the cell has no second list. */
static uint32_t g2_list(const struct g2_cell *c, uint32_t part, uint32_t vtx, uint32_t tex, uint32_t clut,
                        uint32_t *out)
{
    const struct gf_cell b = g2_base(c);
    if (part != 0u && (c->kind != G2_NEXT || c->arg != G2_N_LIST)) {
        return 0u;
    }
    uint32_t n = gf_list(&b, vtx, 0, tex, clut, out) - 3u;      /* up to its PRIM */
    if (c->kind == G2_NEXT && c->arg == G2_N_TO_XF) {
        out[n - 1u] |= 0x00800000u;                             /* its VTYPE: through mode first */
    }
    const uint32_t type = out[n - 1u], address = n - 2u;
#define G2_W(cmd, data) (out[n++] = ((uint32_t)(cmd) << 24) | ((uint32_t)(data) & 0x00ffffffu))
#define G2_PRIM(prim, count) G2_W(0x04, ((uint32_t)(prim) << 16) | (count))
    if (c->kind == G2_SNAP) {
        const uint32_t sprites = (c->arg & 2u) != 0u;
        G2_PRIM(sprites ? 6 : 3, sprites ? 32 : 96);
    } else if (c->kind == G2_LINE) {
        G2_PRIM(1, 2);
    } else if (c->kind == G2_REGION && c->arg < 2u) {
        G2_PRIM(6, 2);
    } else if (c->kind != G2_NEXT) {
        G2_PRIM(3, 3);
    } else if (part != 0u) {
        out[address] = 0x01000000u | ((vtx + 64u) & 0x00ffffffu);     /* the fifth vertex, 16 bytes each */
        G2_PRIM(7, 2);
    } else {
        const uint32_t form = c->arg;
        const uint32_t sprite = form == G2_N_SPRITE || form == G2_N_SPRITE_WORLD;
        if (sprite) {
            G2_PRIM(6, 1);
        } else {
            G2_PRIM(form == G2_N_TRIS ? 3 : form == G2_N_FAN ? 5 : form == G2_N_LINES ? 2 : 4, 4);
        }
        if (form == G2_N_WORLD || form == G2_N_VIEW || form == G2_N_SPRITE_WORLD) {
            const uint32_t matrix = form == G2_N_VIEW ? 0x3cu : 0x3au;
            G2_W(matrix, 9);                                    /* 16 pixels to the right */
            G2_W(matrix + 1u, gf_fbits(0.5f) >> 8);
        } else if (form == G2_N_CENTRE) {
            G2_W(0x45, gf_fbits(2064.0f) >> 8);
        } else if (form == G2_N_OFFSET) {
            G2_W(0x4c, (2048u - 48u) << 4);
        } else if (form == G2_N_SHADE) {
            G2_W(0x50, 1);
        } else if (form == G2_N_TSCALE) {
            G2_W(0x48, gf_fbits(0.5f) >> 8);
        } else if (form == G2_N_FORMAT || form == G2_N_TO_THROUGH || form == G2_N_TO_XF) {
            G2_W(0x01, vtx + G2_ALT + 64u);                     /* the fifth vertex of the second form */
            G2_W(0x12, form == G2_N_FORMAT ? 0x190u : type ^ 0x00800000u);
        }
        if (sprite) {
            G2_W(0x01, vtx + 48u);                              /* the fourth corner */
            G2_PRIM(7, 1);
        } else if (form == G2_N_TWICE) {
            G2_PRIM(7, 1);
            G2_PRIM(7, 1);
        } else if (form != G2_N_LIST) {
            G2_PRIM(7, 2);
        }
    }
    G2_W(0x0f, 0);
    G2_W(0x0c, 0);
#undef G2_PRIM
#undef G2_W
    return n;
}

/* FNV-1a 64 over the whole buffer, each word little-endian. */
static uint64_t g2_digest(const uint32_t *px)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < GF_STRIDE * GF_ROWS; i++) {
        for (uint32_t b = 0; b < 4u; b++) {
            h ^= (px[i] >> (8u * b)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}
/* ==== end of the GE family edge cells ==== */

#define G2_PIXELS 64u               /* pixels of no vertex colour that a cell records */

/* Both cases of this section differ only in the table they draw. */
#if PSP_ORACLE_CASE == GE_CASE_CORNER_GRID
#define G2_TABLE g3_cells
#define G2_TABLE_COUNT G3_CELL_COUNT
#else
#define G2_TABLE g2_cells
#define G2_TABLE_COUNT G2_CELL_COUNT
#endif

static uint32_t s_g2_list[GF_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_g2_px[GF_BLOCK_WORDS];

struct g2_result {
    int qid, qid2, draw_state, idle, reset_rc;
    uint32_t elapsed, guard;
};

/* One draw of the whole buffer, as gf_attempt of the first cells: clear, queue one list or two, wait
   (bounded) and read back. */
static void g2_attempt(uint32_t second, struct g2_result *r)
{
    volatile uint32_t *fb = gf_fb();
    memset(r, 0, sizeof(*r));
    for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
        fb[i] = 0u;
    }
    __asm__ volatile("sync" ::: "memory");
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_gf_ctx;
    sceKernelDcacheWritebackAll();
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    r->qid = sceGeListEnQueue(s_gf_list, NULL, -1, &args);
    if (second != 0u && r->qid >= 0) {
        r->qid2 = sceGeListEnQueue(s_g2_list, NULL, -1, &args);
    }
    for (unsigned i = 0; i < GF_WAIT_POLLS; i++) {
        r->draw_state = sceGeDrawSync(1);
        r->idle = r->draw_state == PSP_GE_LIST_DONE;
        if (r->idle) {
            break;
        }
        sceKernelDelayThread(GF_WAIT_POLL_US);
    }
    r->elapsed = sceKernelGetSystemTimeLow() - t0;
    if (!r->idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        r->reset_rc = sceGeBreak(1, &param);
        for (unsigned i = 0; i < GF_WAIT_POLLS; i++) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
                break;
            }
            sceKernelDelayThread(GF_WAIT_POLL_US);
        }
    }
    for (uint32_t i = 0; i < GF_BLOCK_WORDS; i++) {
        s_g2_px[i] = fb[i];
    }
    for (uint32_t i = GF_BLOCK_WORDS; i < GF_SAVE_WORDS; i++) {
        r->guard += fb[i] != 0u;
    }
}

/* One cell, then its records: `<cell>-draw` (both queue ids, the wait outcome, the digest of the buffer,
   its lit pixels, the draws made and the guard words found written), `<cell>-m0..m3`, eight rows each: a
   nibble per pixel, the leftmost in the low bits, 0 not drawn, 1 + k vertex colour k, 9, 10 and 11 the
   mean of vertex colours 0 and 1, 1 and 2, and 2 and 0, 15 any other; and
   `<cell>-px`, the first 64 pixels of class 15 in reading order. Returns 0 when a list did not end. */
static int g2_draw(const struct g2_cell *c)
{
    static char row[48];
    static uint32_t map[GF_BLOCK_WORDS / 8u];
    static uint32_t other[G2_PIXELS];
    struct g2_result r;
    uint32_t attempts = 0u, lit = 0u, others = 0u;
    hle_step(c->name);
    const uint32_t size = g2_vertices(c, s_gf_vtx);
    gf_bytes(1u, s_gf_tex, GF_TEX_BYTES);
    const uint32_t words = g2_list(c, 0u, gf_phys(s_gf_vtx), gf_phys(s_gf_tex), gf_phys(s_gf_clut), s_gf_list);
    const uint32_t second = g2_list(c, 1u, gf_phys(s_gf_vtx), gf_phys(s_gf_tex), gf_phys(s_gf_clut),
                                    s_g2_list);
    do {
        g2_attempt(second, &r);
        attempts++;
    } while (r.idle && r.guard != 0u && attempts < GF_ATTEMPTS);
    memset(map, 0, sizeof(map));
    memset(other, 0, sizeof(other));
    for (uint32_t i = 0; i < GF_BLOCK_WORDS; i++) {
        uint32_t cls = s_g2_px[i] != 0u ? 15u : 0u;
        for (uint32_t k = 0; k < 8u; k++) {
            /* The alpha byte is the stencil, which no cell writes. */
            cls = cls != 0u && ((s_g2_px[i] ^ gf_col(k)) & 0x00ffffffu) == 0u ? k + 1u : cls;
        }
        for (uint32_t k = 0; k < 3u; k++) {
            const uint32_t mean = ((gf_col(k) >> 1) & 0x007f7f7fu) + ((gf_col((k + 1u) % 3u) >> 1) & 0x007f7f7fu);
            cls = cls == 15u && (s_g2_px[i] & 0x00ffffffu) == mean ? k + 9u : cls;
        }
        lit += cls != 0u;
        if (cls == 15u && others < G2_PIXELS) {
            other[others++] = s_g2_px[i];
        }
        map[i / 8u] |= cls << (4u * (i % 8u));
    }
    const uint64_t digest = g2_digest(s_g2_px);
    const uint32_t draw[14] = {(uint32_t)r.qid, (uint32_t)r.qid2, (uint32_t)r.draw_state, r.elapsed,
                               (uint32_t)r.idle, (uint32_t)r.reset_rc, words, second, (uint32_t)digest,
                               (uint32_t)(digest >> 32), lit, size, attempts, r.guard};
    snprintf(row, sizeof(row), "%s-draw", c->name);
    hle_record(row, !r.idle ? "TIMEOUT" : r.qid < 0 || r.qid2 < 0 || r.guard != 0u ? "FAIL" : "PASS",
               (uint32_t)r.qid, draw, 14);
    for (uint32_t i = 0; i < 4u; i++) {
        snprintf(row, sizeof(row), "%s-m%u", c->name, (unsigned int)i);
        hle_record(row, "PASS", i, &map[64u * i], 64);
    }
    snprintf(row, sizeof(row), "%s-px", c->name);
    hle_record(row, "PASS", others, other, G2_PIXELS);
    return r.idle;
}

static int hle_run(void)
{
    volatile uint32_t *fb = gf_fb();
    (void)gf_cells;     /* only the first cells' base state and helpers are used here */
    (void)g2_cells;
    (void)g3_cells;
    (void)gf_indices;
    (void)gf_vertices;
    (void)gf_blocks;
    (void)gf_dst;
    (void)gf_digest;
    hle_step("vram-save");
    for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
        s_gf_save[i] = fb[i];
    }
    gf_bytes(30u, s_gf_clut, GF_CLUT_BYTES);
    int going = 1;
    for (uint32_t i = 0; i < G2_TABLE_COUNT && going; i++) {
        going = g2_draw(&G2_TABLE[i]);
    }
    hle_step("vram-restore");
    /* An XMB frame between the copy and the check changes the block, as in g2_draw. */
    uint32_t mismatches = 1u;
    for (uint32_t attempt = 0; attempt < GF_ATTEMPTS && mismatches != 0u; attempt++) {
        for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
            fb[i] = s_gf_save[i];
        }
        __asm__ volatile("sync" ::: "memory");
        mismatches = 0u;
        for (uint32_t i = 0; i < GF_SAVE_WORDS; i++) {
            mismatches += fb[i] != s_gf_save[i];
        }
    }
    const uint32_t restore[2] = {GF_SAVE_WORDS, mismatches};
    hle_record("vram-restore", mismatches == 0u ? "PASS" : "FAIL", 0, restore, 2);
    return going;
}

#endif /* GE_CASE_FAMILY or GE_CASE_FAMILY_EDGES */

#endif /* the GE family cases */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE || PSP_ORACLE_CASE == GE_CASE_TEX_CACHE_2

#include <pspdisplay.h>
#include <psputils.h>

/* ==== When a rewritten texture shows (PSP-GE-TEXCACHE-001, #5676, #3311) ====
 * PSP-GE-RTT-001 measured that a texture fetched before in the same list is read old until a TEXFLUSH,
 * and that TEXSYNC does not help. This asks what it left open. Each cell draws a texture 1:1 (the first
 * fetch, after a TEXFLUSH), rewrites it, does one thing or nothing (X) and draws it again. Every texel
 * tells its generation (red: 0x31 old, 0x62 new) and its place (green and blue), so the second picture
 * says which texels the GE took old, which new.
 *
 * Where: "next" waits for the first list, rewrites, and queues a second list. "same" is one list that the
 * CPU holds at a stall address after the first draw (sceGeListUpdateStallAddr; no SIGNAL). X, in front of
 * the second draw: bare nothing, not even a texture word; addr the same texture address and width again;
 * swap another address, then the first again; flush TEXFLUSH; sync TEXSYNC; o1 to o16 a draw of another
 * texture of 1 to 16 KiB, then the first address again. Every list but the first of a cell starts with
 * the GE's state as it was: no list-start TEXFLUSH.
 *
 * Cells, by first word:
 *   ram, vram   a 32x32 8888 page (4 KiB) in main memory or VRAM, stored through the uncached address;
 *               -cw- stored through the cache and written back, -cn- without the write-back;
 *               ram-next-wait: bare, 50 ms later.
 *   big         a 128x64 page (32 KiB): its map has a bit for each 4 texels (16 bytes).
 *   clut        a 32x32 T8 page whose palette (1 KiB) is rewritten; X: bare, reload CLUTLOAD, flush, both,
 *               addr the palette's address without a load. clut-vram: the palette in VRAM.
 *   t8          the same page, its indices rewritten.
 *   rtt         the page is a picture (VRAM, 64 wide): the GE draws flat green over all of it.
 *   over        green over all of it, then blue through a second frame buffer that starts at its row 32;
 *               rows 24 to 39 are read, after an earlier read (warm) or without one (cold).
 *   xfer        the GE copies the new texels there with a block transfer.
 *   line        the first draw reads one texel (5, 3), one row or one column; the second all: the old
 *               texels are what the first had brought into the cache. line-swz: a swizzled page.
 *   k1          a 16x16 page (1 KiB) and another texture of 1 to 16 KiB in between.
 *
 * Records per cell: `<cell>-draw` (16 words: lists queued, the last sceGeListEnQueue result, its
 * sceGeListSync and sceGeDrawSync peeks, idle, sceGeBreak's result, whether the stall was reached (1; 2 for
 * no stall asked), microseconds of the first and of the last wait, texels (or palette entries) that memory
 * holds new just before the second draw and how many there are, the first picture's old, new, third and
 * other texels, the list length), `<cell>-tex` (8 words: the second picture's old, new, third (blue) and
 * other texels, the first old, new and other index, the first other pixel) and `<cell>-old` (64 words: a bit
 * for each texel that is old, row by row, 32 a word; for big a bit for each 4).
 *
 * Safety: the game context only (nothing scanned out), else every record is SKIP and neither VRAM nor the
 * GE is touched. VRAM is written at 0x100000 to 0x13ffff only. Every wait has an end; a list that does not
 * end is broken off once, and every later record is SKIP. The cells with a stall come last. */

#define TC_B_OFFSET 0x00100000u    /* pictures: 128 wide, 256 rows, 8888 */
#define TC_Z_OFFSET 0x00130000u    /* set, never read or written */
#define TC_T_OFFSET 0x00124000u    /* the texture in VRAM: up to 32 KiB, 8 KiB aligned */
#define TC_CLUT_OFFSET 0x0012e000u
#define TC_B_W 128u
#define TC_B_H 256u
#define TC_PAGE_BYTES 0x8000u
#define TC_LIST_WORDS 512u
#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
#define TC_VTX_WORDS 80u
#else
#define TC_VTX_WORDS 160u
#endif
#define TC_POLLS 5000u
#define TC_POLL_US 100u
#define TC_GREEN 0x00c000u
#define TC_BLUE 0xc00000u
#define TC_STALLING 3
#define TC_SENTINEL 0xa5a5a5a5u

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
enum { TC_PAGE, TC_BIG, TC_CLUT, TC_T8, TC_RTT, TC_OVER_COLD, TC_OVER_WARM, TC_XFER, TC_LINE_ONE, TC_LINE_ROW,
       TC_LINE_COL, TC_LINE_SWZ, TC_K1 };
enum { TX_BARE, TX_ADDR, TX_SWAP, TX_FLUSH, TX_SYNC, TX_O1, TX_O2, TX_O4, TX_O8, TX_O16, TX_WAIT, TX_LOAD, TX_BOTH };
enum { TW_UNCACHED, TW_CACHED, TW_NO_WRITEBACK };

struct tc_cell {
    const char *name;
    uint8_t kind, vram, same, x, how;
};

#define TC_CELL_COUNT 103u
static const struct tc_cell s_tc_cells[TC_CELL_COUNT] = {
    {"ram-next-bare", TC_PAGE, 0, 0, TX_BARE, 0}, {"ram-next-addr", TC_PAGE, 0, 0, TX_ADDR, 0},
    {"ram-next-swap", TC_PAGE, 0, 0, TX_SWAP, 0}, {"ram-next-flush", TC_PAGE, 0, 0, TX_FLUSH, 0},
    {"ram-next-sync", TC_PAGE, 0, 0, TX_SYNC, 0}, {"ram-next-o1", TC_PAGE, 0, 0, TX_O1, 0},
    {"ram-next-o2", TC_PAGE, 0, 0, TX_O2, 0}, {"ram-next-o4", TC_PAGE, 0, 0, TX_O4, 0},
    {"ram-next-o8", TC_PAGE, 0, 0, TX_O8, 0}, {"ram-next-o16", TC_PAGE, 0, 0, TX_O16, 0},
    {"ram-next-wait", TC_PAGE, 0, 0, TX_WAIT, 0},
    {"vram-next-bare", TC_PAGE, 1, 0, TX_BARE, 0}, {"vram-next-addr", TC_PAGE, 1, 0, TX_ADDR, 0},
    {"vram-next-swap", TC_PAGE, 1, 0, TX_SWAP, 0}, {"vram-next-flush", TC_PAGE, 1, 0, TX_FLUSH, 0},
    {"vram-next-sync", TC_PAGE, 1, 0, TX_SYNC, 0}, {"vram-next-o1", TC_PAGE, 1, 0, TX_O1, 0},
    {"vram-next-o2", TC_PAGE, 1, 0, TX_O2, 0}, {"vram-next-o4", TC_PAGE, 1, 0, TX_O4, 0},
    {"vram-next-o8", TC_PAGE, 1, 0, TX_O8, 0}, {"vram-next-o16", TC_PAGE, 1, 0, TX_O16, 0},
    {"ram-next-cw-bare", TC_PAGE, 0, 0, TX_BARE, TW_CACHED}, {"ram-next-cw-flush", TC_PAGE, 0, 0, TX_FLUSH, TW_CACHED},
    {"ram-next-cn-bare", TC_PAGE, 0, 0, TX_BARE, TW_NO_WRITEBACK},
    {"ram-next-cn-flush", TC_PAGE, 0, 0, TX_FLUSH, TW_NO_WRITEBACK},
    {"vram-next-cw-bare", TC_PAGE, 1, 0, TX_BARE, TW_CACHED},
    {"vram-next-cw-flush", TC_PAGE, 1, 0, TX_FLUSH, TW_CACHED},
    {"vram-next-cn-bare", TC_PAGE, 1, 0, TX_BARE, TW_NO_WRITEBACK},
    {"vram-next-cn-flush", TC_PAGE, 1, 0, TX_FLUSH, TW_NO_WRITEBACK},
    {"big-ram-next-bare", TC_BIG, 0, 0, TX_BARE, 0}, {"big-ram-next-flush", TC_BIG, 0, 0, TX_FLUSH, 0},
    {"big-vram-next-bare", TC_BIG, 1, 0, TX_BARE, 0}, {"big-vram-next-flush", TC_BIG, 1, 0, TX_FLUSH, 0},
    {"clut-next-bare", TC_CLUT, 0, 0, TX_BARE, 0}, {"clut-next-load", TC_CLUT, 0, 0, TX_LOAD, 0},
    {"clut-next-flush", TC_CLUT, 0, 0, TX_FLUSH, 0}, {"clut-next-both", TC_CLUT, 0, 0, TX_BOTH, 0},
    {"clut-next-addr", TC_CLUT, 0, 0, TX_ADDR, 0}, {"clut-next-cw-load", TC_CLUT, 0, 0, TX_LOAD, TW_CACHED},
    {"clut-next-cn-load", TC_CLUT, 0, 0, TX_LOAD, TW_NO_WRITEBACK},
    {"clut-vram-next-bare", TC_CLUT, 1, 0, TX_BARE, 0}, {"clut-vram-next-load", TC_CLUT, 1, 0, TX_LOAD, 0},
    {"t8-next-bare", TC_T8, 0, 0, TX_BARE, 0}, {"t8-next-flush", TC_T8, 0, 0, TX_FLUSH, 0},
    {"rtt-next-bare", TC_RTT, 1, 0, TX_BARE, 0}, {"rtt-next-addr", TC_RTT, 1, 0, TX_ADDR, 0},
    {"rtt-next-flush", TC_RTT, 1, 0, TX_FLUSH, 0},
    {"over-cold-next-bare", TC_OVER_COLD, 1, 0, TX_BARE, 0}, {"over-cold-next-flush", TC_OVER_COLD, 1, 0, TX_FLUSH, 0},
    {"over-warm-next-bare", TC_OVER_WARM, 1, 0, TX_BARE, 0}, {"over-warm-next-flush", TC_OVER_WARM, 1, 0, TX_FLUSH, 0},
    {"xfer-next-bare", TC_XFER, 1, 0, TX_BARE, 0}, {"xfer-next-flush", TC_XFER, 1, 0, TX_FLUSH, 0},
    /* One list, no stall: the GE itself changes the picture. */
    {"rtt-same-bare", TC_RTT, 1, 1, TX_BARE, 0}, {"rtt-same-flush", TC_RTT, 1, 1, TX_FLUSH, 0},
    {"over-cold-same-bare", TC_OVER_COLD, 1, 1, TX_BARE, 0}, {"over-cold-same-flush", TC_OVER_COLD, 1, 1, TX_FLUSH, 0},
    {"over-warm-same-bare", TC_OVER_WARM, 1, 1, TX_BARE, 0}, {"over-warm-same-flush", TC_OVER_WARM, 1, 1, TX_FLUSH, 0},
    {"xfer-same-bare", TC_XFER, 1, 1, TX_BARE, 0}, {"xfer-same-flush", TC_XFER, 1, 1, TX_FLUSH, 0},
    /* One list, held at a stall while the CPU stores. */
    {"ram-same-bare", TC_PAGE, 0, 1, TX_BARE, 0}, {"ram-same-addr", TC_PAGE, 0, 1, TX_ADDR, 0},
    {"ram-same-swap", TC_PAGE, 0, 1, TX_SWAP, 0}, {"ram-same-flush", TC_PAGE, 0, 1, TX_FLUSH, 0},
    {"ram-same-sync", TC_PAGE, 0, 1, TX_SYNC, 0}, {"ram-same-o1", TC_PAGE, 0, 1, TX_O1, 0},
    {"ram-same-o2", TC_PAGE, 0, 1, TX_O2, 0}, {"ram-same-o4", TC_PAGE, 0, 1, TX_O4, 0},
    {"ram-same-o8", TC_PAGE, 0, 1, TX_O8, 0}, {"ram-same-o16", TC_PAGE, 0, 1, TX_O16, 0},
    {"vram-same-bare", TC_PAGE, 1, 1, TX_BARE, 0}, {"vram-same-addr", TC_PAGE, 1, 1, TX_ADDR, 0},
    {"vram-same-swap", TC_PAGE, 1, 1, TX_SWAP, 0}, {"vram-same-flush", TC_PAGE, 1, 1, TX_FLUSH, 0},
    {"vram-same-sync", TC_PAGE, 1, 1, TX_SYNC, 0}, {"vram-same-o1", TC_PAGE, 1, 1, TX_O1, 0},
    {"vram-same-o2", TC_PAGE, 1, 1, TX_O2, 0}, {"vram-same-o4", TC_PAGE, 1, 1, TX_O4, 0},
    {"vram-same-o8", TC_PAGE, 1, 1, TX_O8, 0}, {"vram-same-o16", TC_PAGE, 1, 1, TX_O16, 0},
    {"ram-same-cw-bare", TC_PAGE, 0, 1, TX_BARE, TW_CACHED}, {"ram-same-cn-flush", TC_PAGE, 0, 1, TX_FLUSH, TW_NO_WRITEBACK},
    {"big-ram-same-bare", TC_BIG, 0, 1, TX_BARE, 0}, {"big-ram-same-flush", TC_BIG, 0, 1, TX_FLUSH, 0},
    {"big-vram-same-bare", TC_BIG, 1, 1, TX_BARE, 0},
    {"line-one", TC_LINE_ONE, 0, 1, TX_BARE, 0}, {"line-row", TC_LINE_ROW, 0, 1, TX_BARE, 0},
    {"line-col", TC_LINE_COL, 0, 1, TX_BARE, 0}, {"line-swz", TC_LINE_SWZ, 0, 1, TX_BARE, 0},
    {"line-vram", TC_LINE_ONE, 1, 1, TX_BARE, 0},
    {"k1-o1", TC_K1, 0, 1, TX_O1, 0}, {"k1-o2", TC_K1, 0, 1, TX_O2, 0}, {"k1-o4", TC_K1, 0, 1, TX_O4, 0},
    {"k1-o8", TC_K1, 0, 1, TX_O8, 0}, {"k1-o16", TC_K1, 0, 1, TX_O16, 0},
    {"clut-same-bare", TC_CLUT, 0, 1, TX_BARE, 0}, {"clut-same-load", TC_CLUT, 0, 1, TX_LOAD, 0},
    {"clut-same-flush", TC_CLUT, 0, 1, TX_FLUSH, 0}, {"clut-same-both", TC_CLUT, 0, 1, TX_BOTH, 0},
    {"clut-same-addr", TC_CLUT, 0, 1, TX_ADDR, 0},
    {"t8-same-bare", TC_T8, 0, 1, TX_BARE, 0}, {"t8-same-flush", TC_T8, 0, 1, TX_FLUSH, 0},
};

_Static_assert(sizeof(s_tc_cells) / sizeof(s_tc_cells[0]) == TC_CELL_COUNT, "TC_CELL_COUNT");
#endif

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
static uint32_t s_tc_page[TC_PAGE_BYTES / 4u] __attribute__((aligned(64)));
static uint32_t s_tc_other[0x4000u / 4u] __attribute__((aligned(64)));
#endif
static uint32_t s_tc_clut[256] __attribute__((aligned(64)));
static uint32_t s_tc_vtx[TC_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_tc_list[TC_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_tc_n;            /* words in the list */
static uint32_t s_tc_v;            /* words of vertices */

static volatile uint32_t *tc_uncached(uint32_t *p)
{
    return (volatile uint32_t *)(uintptr_t)((uint32_t)(uintptr_t)p | 0x40000000u);
}

static uint32_t tc_phys(const uint32_t *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

static uint32_t *tc_vram(uint32_t offset)
{
    return (uint32_t *)((uintptr_t)sceGeEdramGetAddr() + offset);
}

static uint32_t tc_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
/* What a cell reads: the texture's size, its width in memory, and the texels of each of the two draws. */
struct tc_shape {
    uint32_t w, h, bufw, t8, swz;
    uint32_t u0, v0, nu, nv;       /* the second draw: every texel that is judged */
    uint32_t fu, fv, fnu, fnv;     /* the first draw, nothing for 0 */
};

static struct tc_shape tc_shape_of(const struct tc_cell *c)
{
    struct tc_shape s = {32u, 32u, 32u, 0u, 0u, 0u, 0u, 32u, 32u, 0u, 0u, 32u, 32u};
    if (c->kind == TC_BIG) {
        s.w = s.bufw = s.nu = s.fnu = 128u;
        s.h = s.nv = s.fnv = 64u;
    } else if (c->kind == TC_K1) {
        s.w = s.h = s.bufw = s.nu = s.nv = s.fnu = s.fnv = 16u;
    } else if (c->kind == TC_CLUT || c->kind == TC_T8) {
        s.t8 = 1u;
    } else if (c->kind == TC_RTT || c->kind == TC_XFER || c->kind == TC_OVER_COLD || c->kind == TC_OVER_WARM) {
        s.h = 64u;
        s.bufw = 64u;
        s.v0 = s.fv = 24u;
        s.nv = s.fnv = 16u;
        if (c->kind == TC_OVER_COLD) {
            s.fnu = s.fnv = 0u;
        }
    } else if (c->kind == TC_LINE_ONE || c->kind == TC_LINE_SWZ) {
        s.swz = c->kind == TC_LINE_SWZ;
        s.fu = 5u;
        s.fv = 3u;
        s.fnu = s.fnv = 1u;
    } else if (c->kind == TC_LINE_ROW) {
        s.fv = 3u;
        s.fnv = 1u;
    } else if (c->kind == TC_LINE_COL) {
        s.fu = 5u;
        s.fnu = 1u;
    }
    return s;
}

static uint32_t tc_colour(uint32_t place, uint32_t fresh)
{
    return 0xff000000u | ((place & 0xffffu) << 8) | (fresh ? 0x62u : 0x31u);
}

static uint32_t tc_index(uint32_t u, uint32_t v, uint32_t fresh)
{
    return (u + v * 7u + (fresh ? 0x80u : 0u)) & 0xffu;
}

/* The word of the texture's memory that holds texel (u, v). */
static uint32_t tc_word(const struct tc_shape *s, uint32_t u, uint32_t v)
{
    if (!s->swz) {
        return v * s->bufw + u;
    }
    return ((v / 8u) * (s->bufw / 4u) + u / 4u) * 32u + (v % 8u) * 4u + u % 4u;
}

/* Generation `fresh` of the texture into `p`. */
static void tc_fill_texture(const struct tc_shape *s, volatile uint32_t *p, uint32_t fresh)
{
    for (uint32_t v = 0; v < s->h; v++) {
        for (uint32_t u = 0; u < s->bufw; u += s->t8 ? 4u : 1u) {
            if (s->t8) {
                p[(v * s->bufw + u) / 4u] = tc_index(u, v, fresh) | (tc_index(u + 1u, v, fresh) << 8) |
                                            (tc_index(u + 2u, v, fresh) << 16) | (tc_index(u + 3u, v, fresh) << 24);
            } else {
                p[tc_word(s, u, v)] = tc_colour(v * s->bufw + u, fresh);
            }
        }
    }
}

static void tc_fill_clut(volatile uint32_t *p, uint32_t fresh)
{
    for (uint32_t i = 0; i < 256u; i++) {
        p[i] = tc_colour(i, fresh);
    }
}

/* The colour of texel (u, v): generation 0 old, 1 new, 2 the third picture. */
static uint32_t tc_expect(const struct tc_cell *c, const struct tc_shape *s, uint32_t u, uint32_t v, uint32_t gen)
{
    if (gen == 2u) {
        return TC_BLUE;
    }
    if (c->kind == TC_CLUT) {
        return tc_colour(tc_index(u, v, 0u), gen) & 0xffffffu;
    }
    if (c->kind == TC_T8) {
        return tc_colour(tc_index(u, v, gen), 0u) & 0xffffffu;
    }
    if (gen == 1u && (c->kind == TC_RTT || c->kind == TC_OVER_COLD || c->kind == TC_OVER_WARM)) {
        return TC_GREEN;
    }
    return tc_colour(v * s->bufw + u, gen) & 0xffffffu;
}
#endif

static void tc_w(uint32_t cmd, uint32_t data)
{
    if (s_tc_n < TC_LIST_WORDS) {
        tc_uncached(s_tc_list)[s_tc_n++] = (cmd << 24) | (data & 0x00ffffffu);
    }
}

/* A frame buffer 8888 at VRAM offset `at`, with the whole of it drawn into. */
static void tc_target(uint32_t at, uint32_t stride, uint32_t rows)
{
    const uint32_t full = (stride - 1u) | ((rows - 1u) << 10);
    tc_w(0x9c, at);
    tc_w(0x9d, stride);
    tc_w(0xd2, 3u);
    tc_w(0x15, 0);
    tc_w(0x16, full);
    tc_w(0xd4, 0);
    tc_w(0xd5, full);
}

static void tc_state(void)
{
    static const uint8_t off_units[13] = {0x17u, 0x1cu, 0x1du, 0x1eu, 0x1fu, 0x20u, 0x21u,
                                          0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    tc_w(0x13, 0);                 /* address offset 0 */
    tc_target(TC_B_OFFSET, TC_B_W, TC_B_H);
    tc_w(0x9e, TC_Z_OFFSET);
    tc_w(0x9f, 64u);
    tc_w(0xd6, 0);
    tc_w(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 13u; i++) {
        tc_w(off_units[i], 0);
    }
    tc_w(0x50, 0);                 /* flat shading */
    tc_w(0xd3, 0);                 /* clear mode off */
    tc_w(0xe7, 1);                 /* depth writes off */
    tc_w(0xe8, 0);
    tc_w(0xe9, 0);
    tc_w(0xdb, 0x00ff0001u);       /* alpha, colour, stencil and depth tests ALWAYS */
    tc_w(0xd8, 1);
    tc_w(0xd9, 0);
    tc_w(0xda, 0);
    tc_w(0xdc, 0x00ff0001u);
    tc_w(0xdd, 0);
    tc_w(0xde, 1);
    tc_w(0xe0, 0);
    tc_w(0xe1, 0);
    tc_w(0xe6, 3);                 /* logic op COPY */
    tc_w(0x53, 0);
    tc_w(0x55, 0xffffffu);
    tc_w(0x58, 0xffu);
    tc_w(0xc0, 0);                 /* UV mapping */
    tc_w(0xc6, 0);                 /* nearest */
    tc_w(0xc7, 0x101u);            /* clamp */
    tc_w(0xc8, 1u);                /* constant level 0 */
    tc_w(0xd0, 0);
    tc_w(0xc9, 0x103u);            /* REPLACE, RGBA */
    tc_w(0xca, 0);
    tc_w(0x48, tc_fbits(1.0f) >> 8);
    tc_w(0x49, tc_fbits(1.0f) >> 8);
    tc_w(0x4a, 0);
    tc_w(0x4b, 0);
    tc_w(0x4c, 0);
    tc_w(0x4d, 0);
}

static void tc_address(uint32_t phys, uint32_t bufw)
{
    tc_w(0xa0, phys);
    tc_w(0xa8, bufw | ((phys >> 8) & 0x000f0000u));
}

static uint32_t tc_log2(uint32_t n)
{
    uint32_t k = 0;
    while ((1u << k) < n) {
        k++;
    }
    return k;
}

static void tc_size(uint32_t w, uint32_t h)
{
    tc_w(0xb8, tc_log2(w) | (tc_log2(h) << 8));
}

static void tc_clut_address(uint32_t phys)
{
    tc_w(0xb0, phys);
    tc_w(0xb1, (phys >> 8) & 0x000f0000u);
}

/* Two vertices of `words` words each, a sprite. */
static void tc_sprite(const uint32_t *v, uint32_t words, uint32_t vtype)
{
    if (s_tc_v + 2u * words > TC_VTX_WORDS) {
        return;
    }
    const uint32_t at = tc_phys(s_tc_vtx) + s_tc_v * 4u;
    for (uint32_t i = 0; i < 2u * words; i++) {
        tc_uncached(s_tc_vtx)[s_tc_v++] = v[i];
    }
    tc_w(0x10, (at >> 8) & 0x000f0000u);
    tc_w(0x12, vtype);
    tc_w(0x01, at);
    tc_w(0x04, (6u << 16) | 2u);
}

static void tc_textured(uint32_t u, uint32_t v, uint32_t nu, uint32_t nv, uint32_t x, uint32_t y)
{
    const float f[10] = {(float)u, (float)v, (float)x, (float)y, 0.0f,
                         (float)(u + nu), (float)(v + nv), (float)(x + nu), (float)(y + nv), 0.0f};
    uint32_t w[10];
    for (uint32_t i = 0; i < 10u; i++) {
        w[i] = tc_fbits(f[i]);
    }
    tc_w(0x1e, 1);
    tc_sprite(w, 5u, 0x00800183u);     /* through, float texture coordinates and position */
}

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
static void tc_flat(uint32_t colour, uint32_t w, uint32_t h)
{
    const uint32_t v[8] = {0xff000000u | colour, 0, 0, 0,
                           0xff000000u | colour, tc_fbits((float)w), tc_fbits((float)h), 0};
    tc_w(0x1e, 0);
    tc_sprite(v, 4u, 0x0080019cu);     /* through, 8888 colour, float position */
}

/* X, in front of the second draw. */
static void tc_between(const struct tc_cell *c, const struct tc_shape *s, uint32_t tex, uint32_t clut)
{
    if (c->x == TX_ADDR && c->kind == TC_CLUT) {
        tc_clut_address(clut);
    } else if (c->x == TX_ADDR) {
        tc_address(tex, s->bufw);
    } else if (c->x == TX_SWAP) {
        tc_address(tc_phys(s_tc_other), 32u);
        tc_address(tex, s->bufw);
    } else if (c->x == TX_SYNC) {
        tc_w(0xcc, 0);
    } else if (c->x >= TX_O1 && c->x <= TX_O16) {
        const uint32_t rows = 8u << (c->x - TX_O1);     /* 32 texels, 128 bytes a row */
        tc_address(tc_phys(s_tc_other), 32u);
        tc_size(32u, rows);
        tc_textured(0u, 0u, 32u, rows, 64u, 128u);
        tc_address(tex, s->bufw);
        tc_size(s->w, s->h);
    }
    if (c->x == TX_LOAD || c->x == TX_BOTH) {
        tc_clut_address(clut);
        tc_w(0xc4, 32u);
    }
    if (c->x == TX_FLUSH || c->x == TX_BOTH) {
        tc_w(0xcb, 0);
    }
}

/* What the GE does to the picture between the two reads. */
static void tc_change_by_ge(const struct tc_cell *c)
{
    if (c->kind == TC_XFER) {
        const uint32_t src = tc_phys(s_tc_page), dst = tc_phys(tc_vram(TC_T_OFFSET));
        tc_w(0xb2, src & 0x00fffff0u);
        tc_w(0xb3, ((src >> 8) & 0x00ff0000u) | 64u);
        tc_w(0xb4, dst & 0x00fffff0u);
        tc_w(0xb5, ((dst >> 8) & 0x00ff0000u) | 64u);
        tc_w(0xeb, 0);
        tc_w(0xec, 0);
        tc_w(0xee, 63u | (63u << 10));
        tc_w(0xea, 1u);                /* 32-bit pixels */
        return;
    }
    tc_target(TC_T_OFFSET, 64u, 64u);
    tc_flat(TC_GREEN, 64u, 64u);
    if (c->kind != TC_RTT) {           /* its rows 32 to 39, through a frame buffer of their own */
        tc_target(TC_T_OFFSET + 32u * 64u * 4u, 64u, 32u);
        tc_flat(TC_BLUE, 64u, 8u);
    }
    tc_target(TC_B_OFFSET, TC_B_W, TC_B_H);
}
#endif

struct tc_wait {
    uint32_t lists;
    int qid, list_state, draw_state, idle, break_rc;
    uint32_t stall, first_us, last_us;
};

static int tc_wait_idle(struct tc_wait *w)
{
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    w->idle = 0;
    for (uint32_t i = 0; w->qid >= 0 && i < TC_POLLS; i++) {
        w->list_state = sceGeListSync(w->qid, 1);
        w->draw_state = sceGeDrawSync(1);
        w->idle = w->draw_state == PSP_GE_LIST_DONE;
        if (w->idle) {
            break;
        }
        sceKernelDelayThread(TC_POLL_US);
    }
    const uint32_t us = sceKernelGetSystemTimeLow() - t0;
    if (w->lists <= 1u) {
        w->first_us = us;
    }
    w->last_us = us;
    if (w->qid >= 0 && !w->idle) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        w->break_rc = sceGeBreak(1, &param);
        for (uint32_t i = 0; i < TC_POLLS && sceGeDrawSync(1) != PSP_GE_LIST_DONE; i++) {
            sceKernelDelayThread(TC_POLL_US);
        }
    }
    if (w->qid < 0 || sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
        s_tc_pending = 0;
    }
    return w->qid >= 0 && w->idle;
}

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
/* Ends the list that starts at word `from` and queues it. The words are stored uncached. */
static int tc_queue(struct tc_wait *w, uint32_t from, uint32_t stall)
{
    tc_w(0x0f, 0);
    tc_w(0x0c, 0);
    __asm__ volatile("sync" ::: "memory");
    s_tc_pending = 1;
    w->qid = sceGeListEnQueue(s_tc_list + from, stall != 0u ? s_tc_list + stall : NULL, -1, NULL);
    w->list_state = w->qid;
    w->draw_state = -1;
    w->lists++;
    return w->qid >= 0;
}

/* The CPU's store of the new generation, as the cell asks. */
static void tc_rewrite(const struct tc_cell *c, const struct tc_shape *s, uint32_t *tex, uint32_t *clut)
{
    uint32_t *const p = c->kind == TC_CLUT ? clut : tex;
    volatile uint32_t *const to = c->how == TW_UNCACHED ? tc_uncached(p) : (volatile uint32_t *)p;
    if (c->kind == TC_CLUT) {
        tc_fill_clut(to, 1u);
    } else {
        tc_fill_texture(s, to, 1u);
    }
    if (c->how == TW_CACHED) {
        sceKernelDcacheWritebackRange(p, c->kind == TC_CLUT ? 1024u : s->bufw * s->h * (s->t8 ? 1u : 4u));
    }
    __asm__ volatile("sync" ::: "memory");
}

/* How many words of the store memory holds, read past the CPU's cache. */
static uint32_t tc_stored(const struct tc_cell *c, const struct tc_shape *s, uint32_t *tex, uint32_t *clut, uint32_t *all)
{
    uint32_t n = 0;
    if (c->kind == TC_CLUT) {
        *all = 256u;
        for (uint32_t i = 0; i < 256u; i++) {
            n += tc_uncached(clut)[i] == tc_colour(i, 1u);
        }
        return n;
    }
    *all = s->bufw * s->h / (s->t8 ? 4u : 1u);
    for (uint32_t i = 0; i < *all; i++) {
        const uint32_t v = tc_uncached(tex)[i];
        n += s->t8 ? (v & 0xffu) == tc_index(i * 4u % s->bufw, i * 4u / s->bufw, 1u) : (v & 0xffu) == 0x62u;
    }
    return n;
}

/* Judges nu x nv pixels of the picture at (0, y): counts[0..3] old, new, third, other; with `out` the
   first of each and the map of the old ones. */
static void tc_judge(const struct tc_cell *c, const struct tc_shape *s, int second, uint32_t *counts, uint32_t *out,
                     uint32_t *map)
{
    volatile uint32_t *const b = tc_uncached(tc_vram(TC_B_OFFSET));
    const uint32_t nu = second ? s->nu : s->fnu, nv = second ? s->nv : s->fnv;
    const uint32_t u0 = second ? s->u0 : s->fu, v0 = second ? s->v0 : s->fv, y0 = second ? 64u : 0u;
    for (uint32_t v = 0; v < nv; v++) {
        for (uint32_t u = 0; u < nu; u++) {
            const uint32_t i = v * nu + u, got = b[(y0 + v) * TC_B_W + u] & 0xffffffu;
            uint32_t k = 0;
            while (k < 3u && got != tc_expect(c, s, u0 + u, v0 + v, k)) {
                k++;
            }
            counts[k]++;
            if (out != NULL && k != 2u) {
                const uint32_t at = k == 3u ? 2u : k;
                if (out[4u + at] == TC_SENTINEL) {
                    out[4u + at] = i;
                    if (k == 3u) {
                        out[7] = got;
                    }
                }
                if (k == 0u) {
                    const uint32_t bit = c->kind == TC_BIG ? i / 4u : i;
                    map[bit / 32u] |= 1u << (bit % 32u);
                }
            }
        }
    }
}

static void tc_records(const char *cell, const char *status, uint32_t result, const uint32_t *draw,
                       const uint32_t *tex, const uint32_t *map)
{
    static char name[64];
    snprintf(name, sizeof(name), "%s-draw", cell);
    hle_record(name, status, result, draw, 16);
    snprintf(name, sizeof(name), "%s-tex", cell);
    hle_record(name, status, result, tex, 8);
    snprintf(name, sizeof(name), "%s-old", cell);
    hle_record(name, status, result, map, 64);
}

/* One cell. Returns 0 when the GE did not end a list: nothing more is queued then. */
static int tc_run_cell(const struct tc_cell *c)
{
    static uint32_t map[64];
    const struct tc_shape s = tc_shape_of(c);
    const int by_ge = c->kind == TC_RTT || c->kind == TC_OVER_COLD || c->kind == TC_OVER_WARM || c->kind == TC_XFER;
    const int held = c->same && !by_ge;
    uint32_t *const tex = c->vram && c->kind != TC_CLUT ? tc_vram(TC_T_OFFSET) : s_tc_page;
    uint32_t *const clut = c->vram && c->kind == TC_CLUT ? tc_vram(TC_CLUT_OFFSET) : s_tc_clut;
    uint32_t draw[16], out[8], first[4] = {0u, 0u, 0u, 0u};
    struct tc_wait w = {0u, -1, -1, -1, 0, 0, 2u, 0u, 0u};
    uint32_t stored = 0, all = 0, from = 0;
    hle_step(c->name);
    memset(map, 0, sizeof(map));
    memset(out, 0, sizeof(out));
    out[4] = out[5] = out[6] = out[7] = TC_SENTINEL;

    /* Nothing of the last cell stays in the CPU's cache; then everything is stored past it. */
    sceKernelDcacheWritebackInvalidateAll();
    volatile uint32_t *const b = tc_uncached(tc_vram(TC_B_OFFSET));
    for (uint32_t i = 0; i < TC_B_W * TC_B_H; i++) {
        b[i] = 0u;
    }
    tc_fill_texture(&s, tc_uncached(tex), 0u);
    if (c->kind == TC_XFER) {
        tc_fill_texture(&s, tc_uncached(s_tc_page), 1u);
    }
    tc_fill_clut(tc_uncached(clut), 0u);
    for (uint32_t i = 0; i < 0x1000u; i++) {
        tc_uncached(s_tc_other)[i] = 0xff000000u | i;
    }

    s_tc_n = 0;
    s_tc_v = 0;
    tc_state();
    tc_w(0xc2, s.swz);
    tc_w(0xc3, s.t8 ? 5u : 3u);
    tc_address(tc_phys(tex), s.bufw);
    tc_size(s.w, s.h);
    if (s.t8) {
        tc_clut_address(tc_phys(clut));
        tc_w(0xc5, 0x00ff03u);         /* 8888 entries */
        tc_w(0xc4, 32u);
    }
    tc_w(0xcb, 0);
    if (s.fnu != 0u) {
        tc_textured(s.fu, s.fv, s.fnu, s.fnv, 0u, 0u);
    }

    int going = 1;
    if (c->same) {
        const uint32_t stall = s_tc_n;
        if (by_ge) {
            tc_change_by_ge(c);
        }
        tc_between(c, &s, tc_phys(tex), tc_phys(clut));
        tc_textured(s.u0, s.v0, s.nu, s.nv, 0u, 64u);
        going = tc_queue(&w, 0u, held ? stall : 0u);
        if (going && held) {
            w.stall = 0u;
            for (uint32_t i = 0; i < TC_POLLS && w.stall == 0u; i++) {
                w.stall = sceGeListSync(w.qid, 1) == TC_STALLING;
                sceKernelDelayThread(TC_POLL_US);
            }
            sceKernelDelayThread(2000u);   /* the first draw's last pixels */
            tc_rewrite(c, &s, tex, clut);
            stored = tc_stored(c, &s, tex, clut, &all);
            (void)sceGeListUpdateStallAddr(w.qid, NULL);
        }
        going = tc_wait_idle(&w);
    } else {
        going = tc_queue(&w, 0u, 0u);
        going = tc_wait_idle(&w) && going;
        if (going && by_ge) {
            from = s_tc_n;
            tc_change_by_ge(c);
            going = tc_queue(&w, from, 0u);
            going = tc_wait_idle(&w) && going;
        } else if (going) {
            tc_rewrite(c, &s, tex, clut);
        }
        if (going && c->x == TX_WAIT) {
            sceKernelDelayThread(50000u);
        }
        if (going) {
            if (!by_ge) {
                stored = tc_stored(c, &s, tex, clut, &all);
            }
            from = s_tc_n;
            tc_between(c, &s, tc_phys(tex), tc_phys(clut));
            tc_textured(s.u0, s.v0, s.nu, s.nv, 0u, 64u);
            going = tc_queue(&w, from, 0u);
            going = tc_wait_idle(&w) && going;
        }
    }

    tc_judge(c, &s, 0, first, NULL, NULL);
    tc_judge(c, &s, 1, out, out, map);
    draw[0] = w.lists;
    draw[1] = (uint32_t)w.qid;
    draw[2] = (uint32_t)w.list_state;
    draw[3] = (uint32_t)w.draw_state;
    draw[4] = (uint32_t)w.idle;
    draw[5] = (uint32_t)w.break_rc;
    draw[6] = w.stall;
    draw[7] = w.first_us;
    draw[8] = w.last_us;
    draw[9] = stored;
    draw[10] = all;
    for (uint32_t i = 0; i < 4u; i++) {
        draw[11u + i] = first[i];
    }
    draw[15] = s_tc_n;
    tc_records(c->name, w.qid < 0 ? "FAIL" : !going ? "TIMEOUT" : w.stall == 0u ? "FAIL" : "PASS", (uint32_t)w.qid,
               draw, out, map);
    return going;
}
#endif

static uint32_t tc_scanout_refusal(void)
{
    hle_step("display-check");
    void *top = NULL;
    int width = 0;
    int format = -1;
    const int fb_rc = sceDisplayGetFrameBuf(&top, &width, &format, PSP_DISPLAY_SETBUF_IMMEDIATE);
    return fb_rc < 0 ? (uint32_t)fb_rc : (uint32_t)(uintptr_t)top;
}

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE
static int hle_run(void)
{
    static const uint32_t zero[64];
    uint32_t why = tc_scanout_refusal();
    const int refused = why != 0u;
    for (uint32_t i = 0; i < TC_CELL_COUNT; i++) {
        if (why != 0u) {
            tc_records(s_tc_cells[i].name, "SKIP", why, zero, zero, zero);
        } else if (!tc_run_cell(&s_tc_cells[i])) {
            why = TC_SENTINEL;
        }
    }
    sceKernelDcacheWritebackInvalidateAll();
    return why == 0u || refused;
}
#endif

#if PSP_ORACLE_CASE == GE_CASE_TEX_CACHE_2
/* ==== The size and the lines of the texture cache (PSP-GE-TEXCACHE-002, #5676, #3311) ====
 * PSP-GE-TEXCACHE-001 measured that texels once read stay old until a TEXFLUSH or until enough others were read: 12 to 16 KiB
 * in all fit its cells. This asks for the rest. Each cell reads a page of texels (after a TEXFLUSH), waits, stores a new
 * generation through the uncached address, and reads the page again in a second list with something in between. No
 * list is held at a stall. Memory holds one word over and over, 0x0a150a15 old and 0x50815081 new, so every
 * format tells old from new; with DXT each block then has one colour.
 *
 *   cap-N       a 4 KiB 8888 page, then N KiB of others that follow it in memory, N 8 to 16; capv-N: in VRAM.
 *   cap1-N      a 1 KiB page.
 *   lru         the page, 8 KiB, the page again, 8 KiB more: old when what was read last stays, new when what came first goes.
 *               Its first picture is the page as read in between.
 *   alias-N     N times 1 KiB, each a multiple of 16 KiB behind the page's first: new texels there tell fixed places.
 *   F-one       F is t4, t8, t16, t32, 565, dxt1, dxt3 or dxt5: a 4 KiB page of it whose texel (5, 3) alone was read: the old
 *               texels are its line. F-oN: the whole page read, then N KiB of others in the same format.
 *   as-A-B      the page is read as A, then as B: 8888, 565, t8, t4, another buffer width, swizzled, or a smaller size.
 *   ctx-*       the second list, the first or an empty one in between has a GE context of its own; -none: none has. The second
 *               list sends the whole state again, without a TEXFLUSH.
 *   xf-X-R      run R, 0 to 7, of a 64x64 page that the GE copies there in the same list, and X in front of the read:
 *               flush, sync-flush, flush-sync, or nop-flush (256 NOPs first).
 *
 * Records per cell: `<cell>` (16 words: lists queued, the last sceGeListEnQueue result, its sceGeListSync and sceGeDrawSync
 * peeks, idle, sceGeBreak's result, microseconds of the first and of the last wait, the first picture's old, new and other
 * texels, the second's, its first other pixel, words of the page) and `<cell>-old` (64 words: a bit for each texel of the
 * second picture that is old, row by row, 32 a word; above 2048 texels a bit for each four in a row).
 *
 * Safety: as ge-tex-cache's. No stall, no SIGNAL; the block transfers come last. */

enum { T2_8888 = 3, T2_565 = 0, T2_T4 = 4, T2_T8 = 5, T2_T16 = 6, T2_T32 = 7, T2_DXT1 = 8, T2_DXT3 = 9, T2_DXT5 = 10 };
enum { T2_CAP, T2_LRU, T2_ALIAS, T2_ONE, T2_AS, T2_CTX, T2_XFER };
#define T2_OLD 0x0a150a15u
#define T2_NEW 0x50815081u
#define T2_MEM_BYTES (0x4000u * 9u)

struct t2_cell {
    char name[20];
    uint8_t kind, fmt, vram, n;     /* n: KiB of others, or which one of its kind */
    uint8_t page;                   /* KiB */
};

struct t2_view { uint32_t fmt, w, h, bufw, swz; };

static uint32_t s_t2_mem[T2_MEM_BYTES / 4u] __attribute__((aligned(64)));
static PspGeContext s_t2_ctx __attribute__((aligned(64)));

static uint32_t t2_bits(uint32_t fmt)
{
    static const uint8_t bits[11] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};
    return bits[fmt];
}

/* A page of `kib` KiB in format `fmt`: 128 bytes a row, 64 with 4 and with 8 bits, 64 texels in 1 KiB of 8888. */
static struct t2_view t2_page(uint32_t fmt, uint32_t kib)
{
    const uint32_t bits = t2_bits(fmt), w = kib == 1u ? 16u : bits == 4u ? 128u : bits == 32u ? 32u : 64u;
    const struct t2_view v = {fmt, w, kib * 8192u / bits / w, w, 0u};
    return v;
}

/* The colour of texel (u, v) when memory is full of `word`. */
static uint32_t t2_colour(uint32_t fmt, uint32_t word, uint32_t u)
{
    const uint32_t half = word & 0xffffu;       /* both halves are alike */
    uint32_t i = half & 0xffu;
    if (fmt == T2_8888) return word & 0xffffffu;
    if (fmt == T2_565 || fmt >= T2_DXT1) {
        const uint32_t dxt = fmt >= T2_DXT1;    /* red in the high bits there */
        const uint32_t r = dxt ? half >> 11 : half & 31u, g = half >> 5 & 63u, b = dxt ? half & 31u : half >> 11;
        return (r << 3 | r >> 2) | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2) << 16;
    }
    if (fmt == T2_T4) i = word >> (4u * (u & 7u)) & 15u;
    if (fmt == T2_T8) i = word >> (8u * (u & 3u)) & 255u;
    return i | (255u - i) << 8 | (i ^ 0x55u) << 16;
}

static int t2_is(uint32_t fmt, uint32_t got, uint32_t want)
{
    const int32_t near = fmt == T2_565 || fmt >= T2_DXT1 ? 8 : 0;       /* how the GE widens 5 and 6 bits */
    for (uint32_t s = 0; s < 24u; s += 8u) {
        const int32_t d = (int32_t)(got >> s & 255u) - (int32_t)(want >> s & 255u);
        if (d > near || d < -near) return 0;
    }
    return 1;
}

static void t2_fill(uint32_t *mem, uint32_t bytes, uint32_t word)
{
    for (uint32_t i = 0; i < bytes / 4u; i++) tc_uncached(mem)[i] = word;
    __asm__ volatile("sync" ::: "memory");
}

static void t2_bind(const struct t2_view *v, uint32_t at)
{
    tc_w(0xc2, v->swz);
    tc_w(0xc3, v->fmt);
    tc_address(at, v->bufw);
    tc_size(v->w, v->h);
}

/* Reads `bytes` of other texels from `at` on in the page's format, all of them: 64 rows a sprite. */
static void t2_others(const struct t2_view *page, uint32_t at, uint32_t bytes)
{
    struct t2_view o = *page;
    const uint32_t rows = bytes / (o.bufw * t2_bits(o.fmt) / 8u);
    o.h = 512u;
    t2_bind(&o, at);
    for (uint32_t v = 0; v < rows; v += 64u) tc_textured(0u, v, o.w, rows - v < 64u ? rows - v : 64u, 0u, 128u);
}

static int t2_queue(struct tc_wait *w, uint32_t from, int own)
{
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_t2_ctx;
    tc_w(0x0f, 0);
    tc_w(0x0c, 0);
    __asm__ volatile("sync" ::: "memory");
    s_tc_pending = 1;
    w->qid = sceGeListEnQueue(s_tc_list + from, NULL, -1, own ? &args : NULL);
    w->list_state = w->qid;
    w->draw_state = -1;
    w->lists++;
    return tc_wait_idle(w);
}

static void t2_judge(const struct t2_view *v, uint32_t u0, uint32_t nu, uint32_t nv, uint32_t y0, uint32_t *n, uint32_t *map, uint32_t *odd)
{
    const uint32_t each = nu * nv > 2048u ? 4u : 1u;
    for (uint32_t y = 0; y < nv; y++) {
        for (uint32_t x = 0; x < nu; x++) {
            const uint32_t got = tc_uncached(tc_vram(TC_B_OFFSET))[(y0 + y) * TC_B_W + x] & 0xffffffu;
            const uint32_t k = t2_is(v->fmt, got, t2_colour(v->fmt, T2_OLD, u0 + x)) ? 0u
                               : t2_is(v->fmt, got, t2_colour(v->fmt, T2_NEW, u0 + x)) ? 1u : 2u;
            const uint32_t bit = (y * nu + x) / each;
            if (k == 2u && n[2] == 0u && odd != NULL) *odd = got;
            if (k == 0u && map != NULL) map[bit / 32u] |= 1u << (bit % 32u);
            n[k]++;
        }
    }
}

/* One cell. Returns 0 when the GE did not end a list: nothing more is queued then. */
static int t2_run_cell(const struct t2_cell *c)
{
    static uint32_t map[64];
    static char name[32];
    const int xfer = c->kind == T2_XFER;
    uint32_t *const mem = c->vram ? tc_vram(TC_T_OFFSET) : s_t2_mem;
    const uint32_t at = tc_phys(mem), bytes = xfer ? 0x4000u : (uint32_t)c->page * 1024u;
    struct t2_view page = xfer ? (struct t2_view){T2_8888, 64u, 64u, 64u, 0u} : t2_page(c->fmt, c->page), then = page;
    struct tc_wait w = {0u, -1, -1, -1, 0, 0, 2u, 0u, 0u};
    uint32_t out[16], first[3] = {0u, 0u, 0u}, second[3] = {0u, 0u, 0u}, odd = 0;
    hle_step(c->name);
    memset(map, 0, sizeof(map));
    if (c->kind == T2_AS) {                     /* A in c->fmt, B by c->n */
        static const struct t2_view as[8] = {
            {T2_565, 64u, 32u, 64u, 0u}, {T2_T8, 128u, 32u, 128u, 0u}, {T2_8888, 32u, 32u, 32u, 0u}, {T2_8888, 32u, 32u, 32u, 0u},
            {T2_T4, 128u, 64u, 128u, 0u}, {T2_8888, 16u, 64u, 16u, 0u}, {T2_8888, 32u, 32u, 32u, 1u}, {T2_8888, 16u, 16u, 32u, 0u},
        };
        then = as[c->n];
    }
    sceKernelDcacheWritebackInvalidateAll();
    volatile uint32_t *const b = tc_uncached(tc_vram(TC_B_OFFSET));
    for (uint32_t i = 0; i < TC_B_W * TC_B_H; i++) b[i] = 0u;
    t2_fill(mem, c->vram ? TC_PAGE_BYTES : T2_MEM_BYTES, T2_OLD);
    if (xfer) t2_fill(s_t2_mem, 0x4000u, T2_NEW);
    for (uint32_t i = 0; i < 256u; i++) tc_uncached(s_tc_clut)[i] = 0xff000000u | t2_colour(T2_T32, i, 0u);

    s_tc_n = 0;
    s_tc_v = 0;
    tc_state();
    tc_clut_address(tc_phys(s_tc_clut));
    tc_w(0xc5, 0x00ff03u);                      /* 8888 entries */
    tc_w(0xc4, 32u);
    t2_bind(&page, at);
    tc_w(0xcb, 0);                              /* the only TEXFLUSH but xf's */
    const uint32_t fw = c->kind == T2_ONE ? 1u : page.w, fh = c->kind == T2_ONE ? 1u : page.h;
    tc_textured(c->kind == T2_ONE ? 5u : 0u, c->kind == T2_ONE ? 3u : 0u, fw, fh, 0u, 0u);
    int going = t2_queue(&w, 0u, c->kind == T2_CTX && c->n == 1u);
    if (going && c->kind == T2_CTX && c->n == 2u) {
        const uint32_t from = s_tc_n;
        going = t2_queue(&w, from, 1);
    }
    if (going) {
        const uint32_t from = s_tc_n;
        if (!xfer) t2_fill(mem, bytes, T2_NEW);
        if (c->kind == T2_CAP && c->n) t2_others(&page, at + bytes, c->n * 1024u);
        if (c->kind == T2_LRU) {
            t2_others(&page, at + bytes, 0x2000u);
            t2_bind(&page, at);
            tc_textured(0u, 0u, page.w, page.h, 0u, 0u);
            t2_others(&page, at + bytes + 0x2000u, 0x2000u);
        }
        for (uint32_t i = 1; c->kind == T2_ALIAS && i <= c->n; i++) t2_others(&page, at + i * 0x4000u, 1024u);
        if (xfer) {
            const uint32_t src = tc_phys(s_t2_mem);
            tc_w(0xb2, src & 0x00fffff0u);
            tc_w(0xb3, (src >> 8 & 0x00ff0000u) | 64u);
            tc_w(0xb4, at & 0x00fffff0u);
            tc_w(0xb5, (at >> 8 & 0x00ff0000u) | 64u);
            tc_w(0xeb, 0);
            tc_w(0xec, 0);
            tc_w(0xee, 63u | 63u << 10);
            tc_w(0xea, 1u);                     /* 32-bit pixels */
            for (uint32_t i = 0; c->n == 3u && i < 256u; i++) tc_w(0x00, 0);
            if (c->n == 1u) tc_w(0xcc, 0);
            tc_w(0xcb, 0);
            if (c->n == 2u) tc_w(0xcc, 0);
        }
        if (c->kind == T2_CTX) tc_state();      /* a list with a context puts the state back at its end */
        if (c->kind != T2_ONE && !xfer) t2_bind(&then, at);
        tc_textured(0u, 0u, then.w, then.h, 0u, 64u);
        going = t2_queue(&w, from, c->kind == T2_CTX && c->n == 0u);
    }
    t2_judge(&page, c->kind == T2_ONE ? 5u : 0u, fw, fh, 0u, first, NULL, NULL);
    t2_judge(&then, 0u, then.w, then.h, 64u, second, map, &odd);
    out[0] = w.lists; out[1] = (uint32_t)w.qid; out[2] = (uint32_t)w.list_state; out[3] = (uint32_t)w.draw_state;
    out[4] = (uint32_t)w.idle; out[5] = (uint32_t)w.break_rc; out[6] = w.first_us; out[7] = w.last_us;
    memcpy(&out[8], first, sizeof(first));
    memcpy(&out[11], second, sizeof(second));
    out[14] = odd;
    out[15] = bytes / 4u;
    const char *const status = w.qid < 0 ? "FAIL" : going ? "PASS" : "TIMEOUT";
    hle_record(c->name, status, second[0], out, 16);
    snprintf(name, sizeof(name), "%s-old", c->name);
    hle_record(name, status, second[0], map, 64);
    return going;
}

static uint32_t s_t2_why;

static void t2_do(uint32_t kind, uint32_t fmt, uint32_t vram, uint32_t n, uint32_t page, const char *form, const char *a, uint32_t b)
{
    static const uint32_t zero[64];
    struct t2_cell c = {"", (uint8_t)kind, (uint8_t)fmt, (uint8_t)vram, (uint8_t)n, (uint8_t)page};
    char old[32];
    if (a != NULL) snprintf(c.name, sizeof(c.name), form, a, (unsigned int)b);
    else snprintf(c.name, sizeof(c.name), form, (unsigned int)b);
    if (s_t2_why == 0u) {
        if (!t2_run_cell(&c)) s_t2_why = TC_SENTINEL;
        return;
    }
    snprintf(old, sizeof(old), "%s-old", c.name);
    hle_record(c.name, "SKIP", s_t2_why, zero, 16);
    hle_record(old, "SKIP", s_t2_why, zero, 64);
}

static int hle_run(void)
{
    static const struct { const char *name; uint8_t fmt; } format[8] = {
        {"t4", T2_T4}, {"t8", T2_T8}, {"t16", T2_T16}, {"t32", T2_T32}, {"565", T2_565},
        {"dxt1", T2_DXT1}, {"dxt3", T2_DXT3}, {"dxt5", T2_DXT5},
    };
    static const struct { const char *name; uint8_t fmt; } as[8] = {
        {"as-8888-565", T2_8888}, {"as-8888-t8", T2_8888}, {"as-565-8888", T2_565}, {"as-t8-8888", T2_T8},
        {"as-t8-t4", T2_T8}, {"as-width", T2_8888}, {"as-swz", T2_8888}, {"as-size", T2_8888},
    };
    static const char *const ctx[4] = {"ctx-second", "ctx-first", "ctx-between", "ctx-none"};
    static const char *const behind[4] = {"flush", "sync-flush", "flush-sync", "nop-flush"};
    static const uint8_t kib[4] = {4, 8, 12, 16};
    s_t2_why = tc_scanout_refusal();
    const int refused = s_t2_why != 0u;
    for (uint32_t n = 8; n <= 16u; n++) t2_do(T2_CAP, T2_8888, 0u, n, 4u, "cap-%u", NULL, n);
    for (uint32_t n = 11; n <= 13u; n++) t2_do(T2_CAP, T2_8888, 1u, n, 4u, "capv-%u", NULL, n);
    for (uint32_t n = 9; n <= 15u; n++) t2_do(T2_CAP, T2_8888, 0u, n, 1u, "cap1-%u", NULL, n);
    t2_do(T2_LRU, T2_8888, 0u, 0u, 4u, "%s", "lru", 0u);
    for (uint32_t n = 2; n <= 8u; n *= 2u) t2_do(T2_ALIAS, T2_8888, 0u, n, 4u, "alias-%u", NULL, n);
    for (uint32_t i = 0; i < 8u; i++) t2_do(T2_AS, as[i].fmt, 0u, i, 4u, "%s", as[i].name, 0u);
    for (uint32_t i = 0; i < 4u; i++) t2_do(T2_CTX, T2_8888, 0u, i, 4u, "%s", ctx[i], 0u);
    for (uint32_t f = 0; f < 8u; f++) {
        t2_do(T2_ONE, format[f].fmt, 0u, 0u, 4u, "%s-one", format[f].name, 0u);
        for (uint32_t k = 0; k < 4u; k++) t2_do(T2_CAP, format[f].fmt, 0u, kib[k], 4u, "%s-o%u", format[f].name, kib[k]);
    }
    for (uint32_t r = 0; r < 32u; r++) t2_do(T2_XFER, T2_8888, 1u, r & 3u, 16u, "xf-%s-%u", behind[r & 3u], r / 4u);
    sceKernelDcacheWritebackInvalidateAll();
    return s_t2_why == 0u || refused;
}
#endif /* GE_CASE_TEX_CACHE_2 */

#endif /* GE_CASE_TEX_CACHE, GE_CASE_TEX_CACHE_2 */

/* ------------------------------------------------------------------------- */
#if GQ_CASE

/* ==== Exact pixel arithmetic (PSP-GE-EXACT-001 to -005, #2808, #6092) ====
 * PSP-GE-RASTER-001 samples each rounding rule with 64 pixels. These cases take every input of a rule: a
 * cell is one 256x256 picture whose pixel (x, y) feeds two free 8-bit values into the rule, so it holds all
 * 65536 pairs. The PSP compares each pixel with the rule src/rt/ge.c uses today (gq_want) and records how many
 * pixels of each channel differ, the picture's FNV-1a 64 digest and the first differences; a cell with differences is
 * also recorded in part as raw pixels. So a cell without a difference proves its rule for every pair, and a
 * cell with some gives the numbers to find the right rule. A difference is a result, not a failure: the status
 * says only whether the list ran.
 *
 *   ge-exact-blend (270)    8888 target: every source factor and every destination factor alone (`s-fN`, `d-fN`; the
 *                           other term is times FIX 0), a FIX that changes from row to row (`s-fix`, `d-fix`), the eight equations
 *                           (`eq-N`), and add, subtract, reverse subtract with source alpha at fixed alphas (`mix-*`).
 *   ge-exact-texfunc (271)  texture functions 0 to 7, RGB and RGBA, colour doubling on and off: colour (`tf-*`) and
 *                           alpha (`ta-*`, read as colour through a source-alpha blend), decal over every texel alpha
 *                           (`dec-*`), blend with other environment colours (`env-*`), every 16-bit texel of the three direct
 *                           formats (`tx-*`), and 16-bit vertex colours (`vc-*`).
 *   ge-exact-filter (272)   bilinear: every texel pair at each of the 16 weights (`lin-wN`), all 256 weight pairs over random
 *                           texels in the four direct formats (`quad-*`), and raw sweeps of a coordinate across a texel
 *                           (`sweep-*`, linear) and across a texel edge (`edge-*`, nearest).
 *   ge-exact-target (273)   16-bit targets: conversion of every value (`conv-*`), dithering of every value by every matrix
 *                           entry (`dith-*`, 8888 too), dithering after a blend (`dbl-*`) and blends over 16-bit
 *                           destinations (`t565-*`, `t5551-*`, `t4444-*`).
 *   ge-exact-raster (274)   fog of every colour by every fog value (`fog-*`) and, raw, for interpolation no rule is claimed for:
 *                           fog values close to a step (`fogs-*`), smooth shading along spans, a triangle and a line
 *                           (`gour-*`), with a w that changes (`gourw`) and a texture in perspective (`persp`).
 *   ge-exact-rest (1272)    -target, -filter and -raster in one launch, with the same records.
 *   ge-exact-steps (289)    PSP-GE-EXACT-007, #6099, all raw: what `gour-*` and `persp*` leave open about the steps of a colour and
 *                           of u/w, v/w and 1/w over a triangle. A texture in perspective where w differs by 16 to 1000 times
 *                           (`pw-*`), with coordinates below 0, over many repeats and in a narrow range (`pu-*`), with one w
 *                           everywhere and in through mode (`pa-*`); smooth triangles whose leftmost corner is not the upper
 *                           one (`gt-*`); lines in the other directions (`gl-*`); and corners at pixel centres with 64 values of
 *                           w (`pc`), which light their pixel or not as 1/w is rounded.
 *   ge-exact-prims (290)    PSP-GE-EXACT-008, raw: strips that go on after a state change, mirrored 2D pictures, sloped
 *                           lines and clear mode (see its section). It also runs in the menu.
 *   ge-depth-views (294)    PSP-GE-DEPTHMAP-001: where depth lies in VRAM beside each picture format, and what the GE
 *                           reaches through the VRAM views (see its section). It also runs in the menu.
 *   ge-region (304)         PSP-GE-REGION-001: where a drawing region that does not start at 0 puts its pixels (see its
 *                           section). It writes all of VRAM.
 *   ge-tall (311)           PSP-GE-TALL-001: rows below the screen. See its section for the VRAM layout and deadline.
 *   ge-mip-chains (342)     PSP-GE-MIP-003, raw: texels, mixing and filters of mip levels that do not halve (see its section).
 *   ge-ram-target (343)     PSP-GE-RAMTARGET-001: where a picture or a depth buffer in main memory goes (see its section). It
 *                           writes all of VRAM.
 *   ge-wide-target (345)    PSP-GE-WIDE-001: columns past 511 and past the buffer's width (see its section). It writes all of VRAM.
 *   ge-sprite-sizes (361)   PSP-GE-SPRITE-002: which sizes of a smoothed 2D picture show their texels exactly (see its section).
 *   ge-sprite-sizes-two (362) PSP-GE-SPRITE-003: the same for sizes whose sides are two different powers of two.
 *
 * Records of a compared cell, `<cell>`: 20 words: qid, the list's last state, sceGeDrawSync(1) after the wait, elapsed us,
 * how the wait ended (GQ_WAIT_*), list words, differing pixels in R, G, B and alpha, digest low and high, then up to
 * two differences (x | y << 16, the pixel, the expected pixel), then the first and the last raw pixel; result: pixels with any difference. If any: `<cell>-bad`
 * (up to 24 further differences, the first in each 11th row on, three words each) and `<cell>-<channel>N`, that channel at
 * the 64x64 grid gq_edge x gq_edge, four pixels to a word, row by row, while the case's budget of raw records lasts.
 * A raw cell: `<cell>`: the first eight words above, then `<cell>-N`: 64 pixels a record.
 *
 * Every list is queued with a GE context, its step line is written before it, the wait polls the list's own state for
 * at most half a second, and after a list that did not end the GE is reset once and every later cell is skipped
 * (one record `skipped`, result: why, 0xfffffffe for the time limit). Except for the cases with their own layouts
 * above, draws require no scanout and use VRAM 0x100000 to 0x17ffff. No SIGNAL, no flash, no stored settings. */

#define GQ_PART(c) (PSP_ORACLE_CASE == (c) || PSP_ORACLE_CASE == GE_CASE_EXACT_REST)
#if PSP_ORACLE_CASE == GE_CASE_TALL
#define GQ_RUN_US 45000000u        /* leave time for the last list and restore */
#else
#define GQ_RUN_US 240000000u       /* no new cell after this long */
#endif
#define GQ_FB 0x00100000u
#define GQ_N 256u
#define GQ_TEXW 512u
#if PSP_ORACLE_CASE == GE_CASE_MIP_CHAINS
#define GQ_STRIDE 256u
#define GQ_TEX_WORDS 65536u         /* two textures of eight levels, 64x64 texels each */
#elif PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS
#define GQ_STRIDE 256u
#define GQ_TEX_WORDS 13312u         /* three 64x64 textures and a 32x32 one */
#elif PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
#define GQ_STRIDE 512u
#define GQ_TEX_WORDS 4736u          /* a 64x64 texture, two of 16x16 with a level 1 */
#elif GE_SPRITE_SIZES
#define GQ_STRIDE 512u
#define GQ_TEX_WORDS 264448u        /* a 512x512 texture, one of 16x16 and two of 32x32 */
#elif GQ_OWN && PSP_ORACLE_CASE != GE_CASE_EXACT_STEPS
#define GQ_STRIDE 256u
#define GQ_TEX_WORDS 4096u
#else
#define GQ_STRIDE 512u
#define GQ_TEX_WORDS (GQ_TEXW * GQ_N)
#endif
#define GQ_LIST_WORDS 4096u
#if PSP_ORACLE_CASE == GE_CASE_DEPTH_VIEWS || PSP_ORACLE_CASE == GE_CASE_REGION || PSP_ORACLE_CASE == GE_CASE_TALL || \
    PSP_ORACLE_CASE == GE_CASE_WIDE
#define GQ_VTX_WORDS 24576u         /* 8192 points of three floats */
#elif PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
#define GQ_VTX_WORDS 24582u         /* 4096 corners and room for one, so that a full list isn't cut */
#else
#define GQ_VTX_WORDS 8192u
#endif
#define GQ_POLLS 5000u              /* 5000 x 100 us */
#define GQ_WAIT_DONE 0u
#define GQ_WAIT_FREED 1u
#define GQ_WAIT_DEADLINE 2u
#define GQ_WAIT_REJECTED 3u
#define GQ_RAW_BUDGET 260u          /* raw records of differing cells, per launch */

static struct {
    uint32_t tex[GQ_TEX_WORDS];
    uint32_t vtx[GQ_VTX_WORDS];
    uint32_t list[GQ_LIST_WORDS];
} s_gq __attribute__((aligned(64)));
static PspGeContext s_gq_ctx __attribute__((aligned(64)));
static uint32_t s_gq_n, s_gq_v;     /* words in the list and in the vertices */
#if !GQ_OWN
static uint32_t s_gq_raw_left = GQ_RAW_BUDGET;
#endif
static uint32_t s_gq_row[80];

#ifndef GQ_PHYS                     /* a host check of the lists may map them elsewhere */
#define GQ_PHYS(p) ((uint32_t)(uintptr_t)(p) & 0x0fffffffu)
#define GQ_VRAM(off) (((uint32_t)(uintptr_t)sceGeEdramGetAddr() | 0x40000000u) + (off))
#endif

/* What pixel (x, y) feeds the rule. t: the texel, v: the vertex colour, d: what the target held. */
enum {
    GQ_SRC,      /* t = x, 255-x, x^55 with alpha y; d = y */
    GQ_DST,      /* t = y; d = x, 255-x, x^55 with alpha y */
    GQ_EQ,       /* t = x, x, 255-x with alpha k; d = y, 255-y, y with alpha m */
    GQ_FIX,      /* t and d = x, 255-x, x^55; the row's FIX = y */
    GQ_FUNC,     /* t = x, 255-x, x^55 with alpha k; v = y, y, 255-y with alpha m */
    GQ_ALPHA,    /* t = white with alpha x; v = white with alpha y */
    GQ_DECAL,    /* t = k, m, 255-k with alpha x; v = y, 255-y, y^55 */
    GQ_TEX16,    /* t = the 16-bit texel y << 8 | x */
    GQ_VCOL,     /* v = 256 random 16-bit colours, a 16x16 sprite each; no texture */
    GQ_LINEAR,   /* texels 2x and 2x + 1 of row y, blended at weight k/16 */
    GQ_QUAD,     /* four texels at weights (x/16)/16 and (y/16)/16 */
    GQ_VALUE,    /* t = the value (x + y/4) & 255 in R, its complement in G, ^55 in B */
    GQ_OVER16,   /* t = x, 255-x, x^55 with alpha k; d = a 16-bit pixel made of y */
    GQ_FOG       /* t = x, 255-x, x^55; row y has fog value y */
};

struct gq_cell {
    char name[20];
    uint8_t pat, psm, texfmt, blend, eq, sf, df, func, dith;
    uint8_t k, m;
    uint32_t fixa, fixb, env, fog;
};

#if !GQ_OWN
static const uint32_t gq_matrix[4][4] = {   /* DITH0 to DITH3; a nibble is a signed entry, x 0 lowest */
    {0u, 0u, 0u, 0u}, {0x3210u, 0x7654u, 0xba98u, 0xfedcu}, {0x1d0cu, 0xf3e2u, 0x0c1du, 0xe2f3u},
    {0x7878u, 0x8787u, 0x7788u, 0x8877u},
};
static const uint8_t gq_edge[64] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 23, 31, 32, 33, 47, 48, 63, 64, 65, 79, 80, 95, 96, 111,
    112, 120, 124, 126, 127, 128, 129, 130, 136, 143, 144, 159, 160, 175, 176, 191, 192, 193, 207, 208, 223, 224, 239, 240,
    247, 248, 250, 251, 252, 253, 254, 255,
};
#endif

/* Whether the case has run so long that no further cell may start. */
static uint32_t s_gq_started, s_gq_stop = 0xffffffffu;
static int gq_late(void)
{
    if (sceKernelGetSystemTimeLow() - s_gq_started < GQ_RUN_US) return 0;
    s_gq_stop = 0xfffffffeu;
    return 1;
}

#if !GQ_OWN || PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
static uint32_t gq_hash(uint32_t i)
{
    uint32_t x = i * 0x9e3779b9u + 0x165667b1u;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    x *= 0x297a2d39u;
    return x ^ (x >> 15);
}
#endif

#if !GQ_OWN
static int gq_clamp(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* A stored pixel or texel as four 8-bit channels, and back by dropping low bits. */
static void gq_unpack(uint32_t fmt, uint32_t p, int *c)
{
    static const uint8_t bits[4][4] = {{5, 6, 5, 0}, {5, 5, 5, 1}, {4, 4, 4, 4}, {8, 8, 8, 8}};
    for (uint32_t i = 0; i < 4u; i++) {
        const uint32_t n = bits[fmt][i], v = p & ((1u << n) - 1u);
        p >>= n;
        c[i] = (int)(n == 8u ? v : n == 6u ? v << 2 | v >> 4 : n == 5u ? v << 3 | v >> 2
                     : n == 4u ? v * 17u : n == 1u ? v * 255u : 255u);
    }
}

static uint32_t gq_pack(uint32_t fmt, const int *c)
{
    const uint32_t r = (uint32_t)c[0], g = (uint32_t)c[1], b = (uint32_t)c[2];
    if (fmt == 3u) return r | g << 8 | b << 16;
    if (fmt == 0u) return r >> 3 | (g >> 2) << 5 | (b >> 3) << 11;
    if (fmt == 1u) return r >> 3 | (g >> 3) << 5 | (b >> 3) << 10;
    return r >> 4 | (g >> 4) << 4 | (b >> 4) << 8;
}

static uint32_t gq_alpha_bits(uint32_t fmt)
{
    return fmt == 3u ? 0xff000000u : fmt == 2u ? 0xf000u : fmt == 1u ? 0x8000u : 0u;
}
#endif

#if PSP_ORACLE_CASE != GE_CASE_DEPTH_VIEWS && PSP_ORACLE_CASE != GE_CASE_REGION
static uint32_t gq_rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    return (r & 255u) | (g & 255u) << 8 | (b & 255u) << 16 | (a & 255u) << 24;
}
#endif

#if !GQ_OWN
/* The texel at (x, y) of a cell's texture, in its format. */
static uint32_t gq_texel(const struct gq_cell *c, uint32_t x, uint32_t y)
{
    const uint32_t ramp = gq_rgba(x, 255u - x, x ^ 0x55u, 0u), v = x + (y >> 2);
    switch (c->pat) {
        case GQ_SRC: return ramp | y << 24;
        case GQ_DST: return gq_rgba(y, y, y, y);
        case GQ_EQ: return gq_rgba(x, x, 255u - x, c->k);
        case GQ_FUNC: case GQ_OVER16: return ramp | (uint32_t)c->k << 24;
        case GQ_ALPHA: return gq_rgba(255u, 255u, 255u, x);
        case GQ_DECAL: return gq_rgba(c->k, c->m, 255u - c->k, x);
        case GQ_TEX16: return y << 8 | x;
        case GQ_LINEAR: return x & 1u ? gq_rgba(y, x >> 1, (x >> 1) ^ 0x55u, 255u) : gq_rgba(x >> 1, y, 255u - (x >> 1), 255u);
        case GQ_QUAD: return c->texfmt == 3u ? gq_hash(y * 512u + x + c->k * 0x100000u) : gq_hash(y * 512u + x + c->k * 0x100000u) >> 16;
        case GQ_VALUE: return gq_rgba(v, 255u - v, v ^ 0x55u, 0u);
        default: return ramp;
    }
}

/* The pixel of the target before the draw. */
static uint32_t gq_before(const struct gq_cell *c, uint32_t x, uint32_t y)
{
    switch (c->pat) {
        case GQ_SRC: return gq_rgba(y, y, y, y);
        case GQ_DST: return gq_rgba(x, 255u - x, x ^ 0x55u, y);
        case GQ_EQ: return gq_rgba(y, 255u - y, y, c->m);
        case GQ_FIX: return gq_rgba(x, 255u - x, x ^ 0x55u, 0x3cu);
        case GQ_OVER16:
            return c->psm == 0u ? (y & 31u) | (y & 63u) << 5 | (y >> 3) << 11
                   : c->psm == 1u ? (y & 31u) | (y >> 3) << 5 | (31u - (y & 31u)) << 10 | (y >> 7) << 15
                                  : (y & 15u) | (y >> 4) << 4 | (15u - (y & 15u)) << 8 | (y >> 4) << 12;
        default: return c->psm == 3u ? 0x3c000000u : 0u;
    }
}

/* v times factor f, which is -255 to 510: floor((2v + 1)(2|f| + 1) / 1024), then f's sign. */
static int gq_product(int v, int f)
{
    const int p = ((2 * v + 1) * (2 * (f < 0 ? -f : f) + 1)) >> 10;
    return f < 0 ? -p : p;
}

static int gq_factor(uint32_t f, int other, int sa, int da, int fix)
{
    if (f > 9u) return fix;
    const int base = f < 2u ? other : f < 4u ? sa : f < 6u ? da : f < 8u ? 2 * sa : 2 * da;
    return f & 1u ? 255 - base : base;
}

/* The raw pixel src/rt/ge.c's rules give at (x, y). */
static uint32_t gq_want(const struct gq_cell *c, uint32_t x, uint32_t y)
{
    int t[4], v[4] = {255, 255, 255, 255}, o[4], d[4];
    const uint32_t before = gq_before(c, x, y);
    if (c->pat == GQ_LINEAR || c->pat == GQ_QUAD) {
        const int four = c->pat == GQ_QUAD;
        const int wx = four ? (int)(x >> 4) : (int)c->k, wy = four ? (int)(y >> 4) : 0;
        const uint32_t u = four ? x : 2u * x, y1 = y < 255u ? y + 1u : y;
        int q[4][4];
        gq_unpack(c->texfmt, gq_texel(c, u, y), q[0]);
        gq_unpack(c->texfmt, gq_texel(c, u + 1u, y), q[1]);
        gq_unpack(c->texfmt, gq_texel(c, u, y1), q[2]);
        gq_unpack(c->texfmt, gq_texel(c, u + 1u, y1), q[3]);
        for (uint32_t i = 0; i < 4u; i++) {
            t[i] = (q[0][i] * (16 - wx) * (16 - wy) + q[1][i] * wx * (16 - wy) +
                    q[2][i] * (16 - wx) * wy + q[3][i] * wx * wy) >> 8;
        }
    } else {
        gq_unpack(c->texfmt, gq_texel(c, x, y), t);
    }
    if (c->pat == GQ_FUNC) {
        v[0] = v[1] = (int)y; v[2] = 255 - (int)y; v[3] = c->m;
    } else if (c->pat == GQ_ALPHA) {
        v[3] = (int)y;
    } else if (c->pat == GQ_DECAL) {
        v[0] = (int)y; v[1] = 255 - (int)y; v[2] = (int)(y ^ 0x55u); v[3] = 0x80;
    } else if (c->pat == GQ_VCOL) {
        gq_unpack(c->texfmt, gq_hash((y >> 4) * 16u + (x >> 4) + 0x500u) & 0xffffu, v);
    }
    const uint32_t fn = c->func & 7u;
    const int rgba = (c->func & 8u) != 0u, two = c->func & 16u ? 2 : 1;
    for (uint32_t i = 0; i < 3u; i++) {
        const int env = (int)(c->env >> (8u * i) & 255u);
        if (c->pat == GQ_VCOL) o[i] = v[i];
        else if (fn == 0u) o[i] = ((v[i] + 1) * t[i] * two) >> 8;
        else if (fn == 1u) o[i] = rgba ? (((v[i] + 1) * (255 - t[3]) + (t[i] + 1) * t[3]) * two) >> 8 : t[i] * two;
        else if (fn == 2u) o[i] = (((255 - t[i]) * v[i] + t[i] * env + 255) * two) >> 8;
        else if (fn == 3u) o[i] = t[i] * two;
        else o[i] = (v[i] + t[i]) * two;
        o[i] = gq_clamp(o[i]);
    }
    o[3] = c->pat == GQ_VCOL || !rgba || fn == 1u ? v[3] : fn == 3u ? t[3] : ((v[3] + 1) * t[3]) >> 8;
    if (c->pat == GQ_FOG) {
        for (uint32_t i = 0; i < 3u; i++) {
            const int f = (int)(c->fog >> (8u * i) & 255u);
            o[i] = ((o[i] + 1) * (int)y + (f + 1) * (255 - (int)y)) >> 8;
        }
    }
    if (c->blend) {
        gq_unpack(c->psm, before, d);
        if (c->psm == 0u) d[3] = 0;
        const uint32_t fa = c->pat == GQ_FIX && c->k == 0u ? y * 0x010101u : c->fixa;
        const uint32_t fb = c->pat == GQ_FIX && c->k != 0u ? y * 0x010101u : c->fixb;
        for (uint32_t i = 0; i < 3u; i++) {
            const int s = gq_product(o[i], gq_factor(c->sf, d[i], o[3], d[3], (int)(fa >> (8u * i) & 255u)));
            const int b = gq_product(d[i], gq_factor(c->df, o[i], o[3], d[3], (int)(fb >> (8u * i) & 255u)));
            const int diff = o[i] - d[i];
            o[i] = c->eq == 0u ? s + b : c->eq == 1u ? s - b : c->eq == 2u ? b - s
                   : c->eq == 3u ? (diff < 0 ? o[i] : d[i]) : c->eq == 4u ? (diff < 0 ? d[i] : o[i])
                   : c->eq == 5u ? (diff < 0 ? -diff : diff) : o[i];
            o[i] = gq_clamp(o[i]);
        }
    }
    if (c->dith) {
        const int n = (int)(gq_matrix[c->dith][y & 3u] >> (4u * (x & 3u)) & 15u);
        for (uint32_t i = 0; i < 3u; i++) o[i] = gq_clamp(o[i] + (n > 7 ? n - 16 : n));
    }
    return gq_pack(c->psm, o) | (before & gq_alpha_bits(c->psm));
}
#endif

static void gq_w(uint32_t cmd, uint32_t data)
{
    if (s_gq_n < GQ_LIST_WORDS) s_gq.list[s_gq_n++] = cmd << 24 | (data & 0x00ffffffu);
}

static uint32_t gq_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void gq_wf(uint32_t cmd, float f)
{
    gq_w(cmd, gq_fbits(f) >> 8);
}

static void gq_vert(float u, float v, uint32_t col, float x, float y, float z)
{
    if (s_gq_v + 6u > GQ_VTX_WORDS) return;
    uint32_t *o = &s_gq.vtx[s_gq_v];
    o[0] = gq_fbits(u); o[1] = gq_fbits(v); o[2] = col;
    o[3] = gq_fbits(x); o[4] = gq_fbits(y); o[5] = gq_fbits(z);
    s_gq_v += 6u;
}

/* PRIM `type` of the vertices from word `first` on. */
static void gq_prim(uint32_t type, uint32_t first)
{
    const uint32_t at = GQ_PHYS(&s_gq.vtx[first]);
    gq_w(0x10u, at >> 8 & 0x000f0000u);
    gq_w(0x01u, at);
    gq_w(0x04u, type << 16 | (s_gq_v - first) / 6u);
}

/* The state every cell starts from: ge-raster's base state on a 512-wide target, texture on. */
static void gq_begin(uint32_t psm, uint32_t texfmt, uint32_t texw, uint32_t log2w, uint32_t filter, uint32_t func,
                     uint32_t env)
{
    static const uint8_t off_units[12] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x20u, 0x21u, 0x22u, 0x23u, 0x24u, 0x25u, 0x27u, 0x28u};
    const uint32_t full = (GQ_N - 1u) | (GQ_N - 1u) << 10, tex = GQ_PHYS(s_gq.tex);
    s_gq_n = 0; s_gq_v = 0;
    gq_w(0x13u, 0);
    gq_w(0x9cu, GQ_FB); gq_w(0x9du, GQ_STRIDE); gq_w(0xd2u, psm);
    gq_w(0x9eu, 0x180000u); gq_w(0x9fu, GQ_STRIDE);
    gq_w(0x15u, 0); gq_w(0x16u, full); gq_w(0xd4u, 0); gq_w(0xd5u, full);
    gq_w(0x4cu, 0); gq_w(0x4du, 0); gq_w(0xd6u, 0); gq_w(0xd7u, 0xffffu);
    for (uint32_t i = 0; i < 12u; i++) gq_w(off_units[i], 0);
    gq_w(0x50u, 0); gq_w(0xd3u, 0); gq_w(0xe7u, 1); gq_w(0xe8u, 0); gq_w(0xe9u, 0);
    gq_w(0xdbu, 0x00ff0001u); gq_w(0xd8u, 1); gq_w(0xd9u, 0); gq_w(0xdau, 0);
    gq_w(0xdcu, 0x00ff0001u); gq_w(0xddu, 0); gq_w(0xdeu, 1); gq_w(0xe6u, 3);
    gq_w(0xcfu, 0); gq_w(0xcdu, 0); gq_w(0xceu, 0); gq_w(0x55u, 0xffffffu); gq_w(0x58u, 0xffu);
    gq_w(0x1eu, 1); gq_w(0xc0u, 0); gq_w(0xc2u, 0); gq_w(0xc3u, texfmt);
    gq_w(0xa0u, tex); gq_w(0xa8u, (tex >> 8 & 0x000f0000u) | texw); gq_w(0xb8u, 8u << 8 | log2w);
    gq_w(0xc6u, filter); gq_w(0xc7u, 0x101u); gq_w(0xc8u, 0);
    gq_w(0xc9u, (func & 7u) | (func & 8u) << 5 | (func & 16u) << 12); gq_w(0xcau, env);
    gq_wf(0x48u, 1.0f); gq_wf(0x49u, 1.0f); gq_w(0x4au, 0); gq_w(0x4bu, 0); gq_w(0xcbu, 0);
    gq_w(0x12u, 0x0080019fu);           /* through, float uv, 8888 colour, float position */
}

#if PSP_ORACLE_CASE != GE_CASE_DEPTH_VIEWS && PSP_ORACLE_CASE != GE_CASE_REGION && PSP_ORACLE_CASE != GE_CASE_RAM_TARGET
/* Transform mode that maps x, y in -1..1 to the 256x256 picture. `wz`: clip w is view z, else 1. */
static void gq_transform(int wz)
{
    gq_w(0x3au, 0);
    for (uint32_t i = 0; i < 12u; i++) gq_wf(0x3bu, i % 4u == 0u ? 1.0f : 0.0f);
    gq_w(0x3cu, 0);
    for (uint32_t i = 0; i < 12u; i++) gq_wf(0x3du, i % 4u == 0u ? 1.0f : 0.0f);
    gq_w(0x3eu, 0);
    for (uint32_t i = 0; i < 16u; i++) {
        gq_wf(0x3fu, i == 0u || i == 5u || (i == 11u && wz) || (i == 15u && !wz) ? 1.0f : 0.0f);
    }
    gq_wf(0x42u, 128.0f); gq_wf(0x43u, 128.0f); gq_w(0x44u, 0);
    gq_wf(0x45u, 2048.0f); gq_wf(0x46u, 2048.0f); gq_wf(0x47u, 32768.0f);
    gq_w(0x4cu, (2048u - 128u) << 4); gq_w(0x4du, (2048u - 128u) << 4);
    gq_w(0x12u, 0x0000019fu);
}
#endif

static uint32_t s_gq_out[20];
#if PSP_ORACLE_CASE == GE_CASE_RAM_TARGET
static void rt_warm(void);
static void rt_watch(int qid, uint32_t t0);
#endif

/* Queue the list, wait for it, and put the first six words of its record into s_gq_out. Returns 0 when the GE is
 * still busy after a reset. */
static int gq_submit(const char *name)
{
    PspGeListArgs args;
    gq_w(0x0fu, 0);
    gq_w(0x0cu, 0);
    if (name != NULL) hle_step(name);
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.context = &s_gq_ctx;
    sceKernelDcacheWritebackAll();
    s_gq_pending = 1;       /* module_stop refuses while the GE may read a list of this program */
#if PSP_ORACLE_CASE == GE_CASE_RAM_TARGET
    rt_warm();
#endif
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gq.list, NULL, -1, &args);
#if PSP_ORACLE_CASE == GE_CASE_RAM_TARGET
    rt_watch(qid, t0);
#endif
    uint32_t wait = qid < 0 ? GQ_WAIT_REJECTED : GQ_WAIT_DEADLINE;
    int state = qid, idle = 1;
    for (uint32_t i = 0; qid >= 0 && i < GQ_POLLS; i++) {
        state = sceGeListSync(qid, 1);
        if (state == PSP_GE_LIST_DONE || (uint32_t)state == 0x80000100u) {
            wait = state == PSP_GE_LIST_DONE ? GQ_WAIT_DONE : GQ_WAIT_FREED;
            break;
        }
        sceKernelDelayThread(100);
    }
    const uint32_t elapsed = sceKernelGetSystemTimeLow() - t0;
    int draw = sceGeDrawSync(1);
    for (uint32_t i = 0; wait <= GQ_WAIT_FREED && draw != PSP_GE_LIST_DONE && i < GQ_POLLS; i++) {
        sceKernelDelayThread(100);      /* the last pixels land a few us after the list's end */
        draw = sceGeDrawSync(1);
    }
    if (wait == GQ_WAIT_DEADLINE) {
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        (void)sceGeBreak(1, &param);
        for (uint32_t i = 0; i < GQ_POLLS && (draw = sceGeDrawSync(1)) != PSP_GE_LIST_DONE; i++) sceKernelDelayThread(100);
        idle = draw == PSP_GE_LIST_DONE;
    }
    s_gq_pending = qid >= 0 && draw != PSP_GE_LIST_DONE;
    const uint32_t out[6] = {(uint32_t)qid, (uint32_t)state, (uint32_t)draw, elapsed, wait, s_gq_n};
    memset(s_gq_out, 0, sizeof(s_gq_out));
    memcpy(s_gq_out, out, sizeof(out));
    return idle && wait != GQ_WAIT_DEADLINE;
}

#if !GQ_OWN || PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS
static uint32_t gq_read(uint32_t psm, uint32_t x, uint32_t y)
{
    const uint32_t i = y * GQ_STRIDE + x;
    return psm == 3u ? *(volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB + i * 4u)
                     : *(volatile uint16_t *)(uintptr_t)GQ_VRAM(GQ_FB + i * 2u);
}

static void gq_write(uint32_t psm, uint32_t x, uint32_t y, uint32_t p)
{
    const uint32_t i = y * GQ_STRIDE + x;
    if (psm == 3u) *(volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB + i * 4u) = p;
    else *(volatile uint16_t *)(uintptr_t)GQ_VRAM(GQ_FB + i * 2u) = (uint16_t)p;
}
#endif

static const char *gq_status(void)
{
    return s_gq_out[4] <= GQ_WAIT_FREED ? "PASS" : s_gq_out[4] == GQ_WAIT_DEADLINE ? "TIMEOUT" : "FAIL";
}

#if !GQ_OWN
/* One compared cell. Returns 0 when nothing more may be queued. */
static int gq_cell(const struct gq_cell *c)
{
    static char row[40];
    if (gq_late()) return 0;
    const uint32_t wide = c->pat == GQ_LINEAR || c->pat == GQ_QUAD ? 512u : 256u;
    for (uint32_t y = 0; y < GQ_N; y++) {
        for (uint32_t x = 0; x < wide; x++) {
            const uint32_t t = gq_texel(c, x, y);
            if (c->texfmt == 3u) s_gq.tex[y * wide + x] = t;
            else ((uint16_t *)s_gq.tex)[y * wide + x] = (uint16_t)t;
        }
        for (uint32_t x = 0; x < GQ_N; x++) gq_write(c->psm, x, y, gq_before(c, x, y));
    }
    __asm__ volatile("sync" ::: "memory");
    const int linear = c->pat == GQ_LINEAR || c->pat == GQ_QUAD;
    gq_begin(c->psm, c->texfmt, wide, wide == 512u ? 9u : 8u, linear ? 0x101u : 0u, c->func, c->env);
    if (c->blend) {
        gq_w(0x21u, 1); gq_w(0xdfu, (uint32_t)c->sf | (uint32_t)c->df << 4 | (uint32_t)c->eq << 8);
        gq_w(0xe0u, c->fixa); gq_w(0xe1u, c->fixb);
    }
    if (c->dith) {
        gq_w(0x20u, 1);
        for (uint32_t i = 0; i < 4u; i++) gq_w(0xe2u + i, gq_matrix[c->dith][i]);
    }
    const float n = (float)GQ_N;
    if (c->pat == GQ_FIX) {
        for (uint32_t y = 0; y < GQ_N; y++) {
            const uint32_t first = s_gq_v;
            gq_w(c->k ? 0xe1u : 0xe0u, y * 0x010101u);
            gq_vert(0.0f, (float)y, 0xffffffffu, 0.0f, (float)y, 0.0f);
            gq_vert(n, (float)y + 1.0f, 0xffffffffu, n, (float)y + 1.0f, 0.0f);
            gq_prim(6u, first);
        }
    } else if (c->pat == GQ_FUNC || c->pat == GQ_ALPHA || c->pat == GQ_DECAL || c->pat == GQ_FOG) {
        if (c->pat == GQ_FOG) {
            gq_transform(0);
            gq_w(0x1fu, 1); gq_w(0xcfu, c->fog); gq_w(0xcdu, 0); gq_wf(0xceu, 1.0f);
        }
        for (uint32_t y = 0; y < GQ_N; y++) {
            const uint32_t col = c->pat == GQ_FUNC ? gq_rgba(y, y, 255u - y, c->m)
                                 : c->pat == GQ_ALPHA ? gq_rgba(255u, 255u, 255u, y)
                                 : c->pat == GQ_DECAL ? gq_rgba(y, 255u - y, y ^ 0x55u, 0x80u) : 0xffffffffu;
            if (c->pat == GQ_FOG) {
                const float z = ((float)y + 0.5f) / 256.0f, y0 = (float)y / 128.0f - 1.0f;
                gq_vert(0.0f, (float)y / 256.0f, col, -1.0f, y0, z);
                gq_vert(1.0f, (float)(y + 1u) / 256.0f, col, 1.0f, y0 + 1.0f / 128.0f, z);
            } else {
                gq_vert(0.0f, (float)y, col, 0.0f, (float)y, 0.0f);
                gq_vert(n, (float)y + 1.0f, col, n, (float)y + 1.0f, 0.0f);
            }
        }
        gq_prim(6u, 0);
    } else if (c->pat == GQ_QUAD || c->pat == GQ_VCOL) {
        if (c->pat == GQ_VCOL) { gq_w(0x1eu, 0); gq_w(0x12u, 0x00800183u | (4u + c->texfmt) << 2); }
        for (uint32_t i = 0; i < 256u; i++) {
            const float x = (float)(i % 16u * 16u), y = (float)(i / 16u * 16u);
            const float wx = (float)(i % 16u) / 16.0f, wy = (float)(i / 16u) / 16.0f;
            const uint32_t col = c->pat == GQ_VCOL ? gq_hash(i + 0x500u) & 0xffffu : 0xffffffffu;
            gq_vert(x + wx, y + wy, col, x, y, 0.0f);
            gq_vert(x + 16.0f + wx, y + 16.0f + wy, col, x + 16.0f, y + 16.0f, 0.0f);
        }
        gq_prim(6u, 0);
    } else {
        const float u0 = linear ? (float)c->k / 16.0f - 0.5f : 0.0f;
        gq_vert(u0, 0.0f, 0xffffffffu, 0.0f, 0.0f, 0.0f);
        gq_vert(u0 + (linear ? 512.0f : n), n, 0xffffffffu, n, n, 0.0f);
        gq_prim(6u, 0);
    }
    const int go_on = gq_submit(c->name);
    uint32_t bad = 0, chan[4] = {0u, 0u, 0u, 0u}, listed = 0, next = 0, first[6] = {0u, 0u, 0u, 0u, 0u, 0u};
    uint64_t digest = 0xcbf29ce484222325ull;
    static const uint32_t field[4][4] = {{0x1fu, 0x7e0u, 0xf800u, 0u}, {0x1fu, 0x3e0u, 0x7c00u, 0x8000u},
                                         {0xfu, 0xf0u, 0xf00u, 0xf000u}, {0xffu, 0xff00u, 0xff0000u, 0xff000000u}};
    memset(s_gq_row, 0, sizeof(s_gq_row));
    for (uint32_t y = 0; y < GQ_N && s_gq_out[4] <= GQ_WAIT_FREED; y++) {
        for (uint32_t x = 0; x < GQ_N; x++) {
            const uint32_t p = gq_read(c->psm, x, y), w = gq_want(c, x, y), diff = p ^ w;
            digest = (digest ^ p) * 0x100000001b3ull;   /* FNV-1a over 32-bit words */
            if (!diff) continue;
            for (uint32_t i = 0; i < 4u; i++) chan[i] += (diff & field[c->psm][i]) != 0u;
            if (bad < 2u) {
                first[bad * 3u] = x | y << 16; first[bad * 3u + 1u] = p; first[bad * 3u + 2u] = w;
            } else if (listed < 24u && y >= next) {
                s_gq_row[listed * 3u] = x | y << 16; s_gq_row[listed * 3u + 1u] = p; s_gq_row[listed * 3u + 2u] = w;
                listed++;
                next = y + 11u;
            }
            bad++;
        }
    }
    memcpy(&s_gq_out[6], chan, sizeof(chan));
    s_gq_out[10] = (uint32_t)digest; s_gq_out[11] = (uint32_t)(digest >> 32);
    memcpy(&s_gq_out[12], first, sizeof(first));
    s_gq_out[18] = gq_read(c->psm, 0u, 0u); s_gq_out[19] = gq_read(c->psm, 255u, 255u);
    hle_record(c->name, gq_status(), bad, s_gq_out, 20);
    if (listed) {
        snprintf(row, sizeof(row), "%s-bad", c->name);
        hle_record(row, "PASS", listed, s_gq_row, listed * 3u);
    }
    for (uint32_t i = 0; i < 3u && bad; i++) {
        uint32_t shift = 0;
        if (!chan[i] || s_gq_raw_left < 16u) continue;
        while (!(field[c->psm][i] >> shift & 1u)) shift++;
        for (uint32_t r = 0; r < 16u; r++) {        /* four grid rows a record */
            memset(s_gq_row, 0, sizeof(s_gq_row));
            for (uint32_t j = 0; j < 256u; j++) {
                const uint32_t p = (gq_read(c->psm, gq_edge[j % 64u], gq_edge[r * 4u + j / 64u]) & field[c->psm][i]) >> shift;
                s_gq_row[j / 4u] |= p << (8u * (j % 4u));
            }
            snprintf(row, sizeof(row), "%s-%c%u", c->name, "rgb"[i], (unsigned int)r);
            hle_record(row, "PASS", r, s_gq_row, 64);
        }
        s_gq_raw_left -= 16u;
    }
    return go_on;
}
#endif

#if GQ_PART(GE_CASE_EXACT_FILTER) || GQ_PART(GE_CASE_EXACT_RASTER) || PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS
/* A raw cell's records after its list: `rows` rows of `cols` pixels from (0, y0), 64 pixels a record. */
static int gq_raw(const char *name, uint32_t psm, uint32_t cols, uint32_t y0, uint32_t rows)
{
    static char row[40];
    if (gq_late()) return 0;
    const int go_on = gq_submit(name);
    hle_record(name, gq_status(), cols | rows << 16, s_gq_out, 8);
    uint32_t n = 0, r = 0;
    for (uint32_t y = y0; y < y0 + rows && s_gq_out[4] <= GQ_WAIT_FREED; y++) {
        for (uint32_t x = 0; x < cols; x++) {
            s_gq_row[n++] = gq_read(psm, x, y);
            if (n < 64u) continue;
            snprintf(row, sizeof(row), "%s-%u", name, (unsigned int)r);
            hle_record(row, "PASS", r++, s_gq_row, n);
            n = 0;
        }
    }
    return go_on;
}

static void gq_clear(uint32_t rows)
{
    for (uint32_t y = 0; y < rows; y++) {
        for (uint32_t x = 0; x < GQ_N; x++) gq_write(3u, x, y, 0u);
    }
    __asm__ volatile("sync" ::: "memory");
}
#endif

#if !GQ_OWN
/* A cell in the 8888 target with REPLACE/RGBA and nothing else on. */
static struct gq_cell gq_plain(uint32_t pat)
{
    struct gq_cell c;
    memset(&c, 0, sizeof(c));
    c.pat = (uint8_t)pat; c.psm = 3u; c.texfmt = 3u; c.func = 11u;
    return c;
}
#endif

#if PSP_ORACLE_CASE == GE_CASE_EXACT_BLEND
static int gq_run_blend(void)
{
    static const uint8_t alpha[5] = {1u, 64u, 127u, 128u, 254u};
    int ok = 1;
    for (uint32_t i = 0; i < 32u && ok; i++) {
        struct gq_cell c = gq_plain(i < 16u ? GQ_SRC : GQ_DST);
        c.blend = 1u;
        c.sf = (uint8_t)(i < 16u ? i : 10u); c.df = (uint8_t)(i < 16u ? 10u : i - 16u);
        if (i < 16u) c.fixa = 0x7f80c0u; else c.fixb = 0x7f80c0u;      /* the other FIX is 0: its product is 0 */
        snprintf(c.name, sizeof(c.name), "%c-f%u", i < 16u ? 's' : 'd', (unsigned int)(i & 15u));
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 2u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_FIX);
        c.blend = 1u; c.sf = 10u; c.df = 10u; c.k = (uint8_t)i;
        snprintf(c.name, sizeof(c.name), "%c-fix", i ? 'd' : 's');
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 8u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_EQ);
        c.blend = 1u; c.eq = (uint8_t)i; c.sf = 10u; c.df = 10u; c.fixa = 0xffffffu; c.fixb = 0xffffffu; c.k = 0x80u; c.m = 0x40u;
        snprintf(c.name, sizeof(c.name), "eq-%u", (unsigned int)i);
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 25u && ok; i++) {      /* SA with 1-SA in three equations, 2SA with 1-2SA, DA with 1-DA */
        static const uint8_t mode[5][3] = {{0, 2, 3}, {1, 2, 3}, {2, 2, 3}, {0, 6, 7}, {0, 4, 5}};
        struct gq_cell c = gq_plain(GQ_EQ);
        c.blend = 1u; c.eq = mode[i / 5u][0]; c.sf = mode[i / 5u][1]; c.df = mode[i / 5u][2];
        c.k = alpha[i % 5u]; c.m = alpha[i % 5u];
        snprintf(c.name, sizeof(c.name), "mix-%u%u%u-%u", (unsigned int)c.eq, (unsigned int)c.sf, (unsigned int)c.df,
                 (unsigned int)c.k);
        ok = gq_cell(&c);
    }
    return ok;
}
#endif

#if PSP_ORACLE_CASE == GE_CASE_EXACT_TEXFUNC
static int gq_run_texfunc(void)
{
    static const uint32_t env[4] = {0x7f0100u, 0xfffe80u, 0x21c040u, 0x5533aau};
    static const uint8_t decal[4][2] = {{0u, 1u}, {127u, 128u}, {64u, 254u}, {33u, 192u}};
    int ok = 1;
    for (uint32_t i = 0; i < 32u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_FUNC);
        c.func = (uint8_t)((i & 7u) | (i >> 3 & 1u) << 3 | (i >> 4) << 4);
        c.k = 0x5au; c.m = 0xc3u; c.env = 0xe0a030u;
        snprintf(c.name, sizeof(c.name), "tf-%u%s%s", (unsigned int)(i & 7u), i & 8u ? "a" : "", i & 16u ? "x2" : "");
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 12u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_ALPHA);
        c.func = (uint8_t)(i < 10u ? i / 2u | (i & 1u) << 3 : i == 10u ? 24u : 26u);
        c.env = 0xffffffu; c.blend = 1u; c.sf = 2u; c.df = 10u;
        snprintf(c.name, sizeof(c.name), "ta-%u%s%s", (unsigned int)(c.func & 7u), c.func & 8u ? "a" : "", c.func & 16u ? "x2" : "");
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 8u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_DECAL);
        c.func = (uint8_t)(9u | (i & 1u) << 4); c.k = decal[i / 2u][0]; c.m = decal[i / 2u][1];
        snprintf(c.name, sizeof(c.name), "dec-%u%s", (unsigned int)(i / 2u), i & 1u ? "x2" : "");
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 8u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_FUNC);
        c.func = (uint8_t)(2u | (i & 1u) << 4); c.env = env[i / 2u]; c.k = 0xffu; c.m = 0xffu;
        snprintf(c.name, sizeof(c.name), "env-%u%s", (unsigned int)(i / 2u), i & 1u ? "x2" : "");
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 5u && ok; i++) {       /* colour of the three formats, then the alpha of two, as colour */
        struct gq_cell c = gq_plain(GQ_TEX16);
        c.texfmt = (uint8_t)(i < 3u ? i : i - 2u);
        if (i >= 3u) { c.func = 12u; c.blend = 1u; c.sf = 2u; c.df = 10u; }     /* ADD to white: 255 times alpha */
        snprintf(c.name, sizeof(c.name), "tx-%u%s", (unsigned int)c.texfmt, i < 3u ? "" : "a");
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 3u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_VCOL);
        c.texfmt = (uint8_t)i;
        snprintf(c.name, sizeof(c.name), "vc-%u", (unsigned int)i);
        ok = gq_cell(&c);
    }
    return ok;
}
#endif

#if GQ_PART(GE_CASE_EXACT_FILTER)
static int gq_run_filter(void)
{
    static const float at[6] = {0.5f, 100.5f, 254.5f, 510.5f, 0.0f, 37.25f};
    char name[20];
    int ok = 1;
    s_gq_raw_left = GQ_RAW_BUDGET;
    for (uint32_t i = 0; i < 16u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_LINEAR);
        c.k = (uint8_t)i;
        snprintf(c.name, sizeof(c.name), "lin-w%u", (unsigned int)i);
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 8u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_QUAD);
        c.texfmt = (uint8_t)(3u - i / 2u); c.k = (uint8_t)i;
        snprintf(c.name, sizeof(c.name), "quad-%u-%u", (unsigned int)c.texfmt, (unsigned int)(i & 1u));
        ok = gq_cell(&c);
    }
    /* Texel (u, v): R = 255 on odd columns, G = u, B = 255 on odd rows and v / 2 on even ones. */
    for (uint32_t y = 0; y < GQ_N; y++) {
        for (uint32_t x = 0; x < 512u; x++) {
            s_gq.tex[y * 512u + x] = gq_rgba(x & 1u ? 255u : 0u, x, y & 1u ? 255u : y >> 1, 255u);
        }
    }
    /* Row 0: a sprite, row 1: a triangle strip, whose u runs one texel (sweep) or 1/16 texel round an edge (edge) in 256
     * pixels; rows 2 and 3 the same backwards. */
    for (uint32_t i = 0; i < 24u && ok; i++) {
        const int edge = i >= 12u;
        const float from = edge ? (float)((int)at[i % 6u] + 1) - 0.03125f : at[i % 6u], span = edge ? 0.0625f : 1.0f;
        const int wrap = i % 12u >= 6u;
        gq_clear(4u);
        gq_begin(3u, 3u, 512u, 9u, edge ? 0u : 0x101u, 11u, 0u);
        if (wrap) gq_w(0xc7u, 0);
        for (uint32_t r = 0; r < 4u; r++) {
            const uint32_t first = s_gq_v;
            const float y = (float)r, a = r < 2u ? from : from + span, b = r < 2u ? from + span : from;
            if (r & 1u) {
                gq_vert(a, 6.5f, 0xffffffffu, 0.0f, y, 0.0f); gq_vert(b, 6.5f, 0xffffffffu, 256.0f, y, 0.0f);
                gq_vert(a, 6.5f, 0xffffffffu, 0.0f, y + 1.0f, 0.0f); gq_vert(b, 6.5f, 0xffffffffu, 256.0f, y + 1.0f, 0.0f);
                gq_prim(4u, first);
            } else {
                gq_vert(a, 6.5f, 0xffffffffu, 0.0f, y, 0.0f); gq_vert(b, 6.5f, 0xffffffffu, 256.0f, y + 1.0f, 0.0f);
                gq_prim(6u, first);
            }
        }
        snprintf(name, sizeof(name), "%s%s-%u", edge ? "edge" : "sweep", wrap ? "-rep" : "", (unsigned int)(i % 6u));
        ok = gq_raw(name, 3u, 256u, 0u, 4u);
    }
    return ok;
}
#endif

#if GQ_PART(GE_CASE_EXACT_TARGET)
static int gq_run_target(void)
{
    static const char *const format[4] = {"565", "5551", "4444", "8888"};
    static const uint8_t alpha[6] = {0u, 1u, 64u, 127u, 128u, 254u};
    int ok = 1;
    s_gq_raw_left = GQ_RAW_BUDGET;
    for (uint32_t i = 0; i < 16u && ok; i++) {      /* no dither, then three matrices, on each format */
        struct gq_cell c = gq_plain(GQ_VALUE);
        c.psm = (uint8_t)(i % 4u); c.dith = (uint8_t)(i / 4u);
        if (c.dith) snprintf(c.name, sizeof(c.name), "dith-%s-%u", format[c.psm], (unsigned int)c.dith);
        else snprintf(c.name, sizeof(c.name), "conv-%s", format[c.psm]);
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 6u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_OVER16);
        c.psm = (uint8_t)(i % 3u); c.dith = (uint8_t)(1u + i / 3u); c.blend = 1u; c.sf = 2u; c.df = 3u; c.k = 0x60u;
        snprintf(c.name, sizeof(c.name), "dbl-%s-%u", format[c.psm], (unsigned int)c.dith);
        ok = gq_cell(&c);
    }
    for (uint32_t i = 0; i < 45u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_OVER16);
        const uint32_t n = i % 15u;
        c.psm = (uint8_t)(i / 15u); c.blend = 1u;
        c.k = n < 6u ? alpha[n] : 0x80u;
        c.sf = 2u; c.df = 3u;
        if (n >= 6u && n < 11u) c.eq = (uint8_t)(n - 5u);                    /* equations 1 to 5 */
        if (n == 11u) { c.sf = 4u; c.df = 5u; }                             /* DA, 1-DA */
        if (n == 12u) { c.sf = 8u; c.df = 9u; }                             /* 2DA, 1-2DA */
        if (n == 13u) { c.sf = 0u; c.df = 1u; }                             /* DC, 1-SC */
        if (n == 14u) { c.sf = 10u; c.df = 10u; c.fixa = 0xffffffu; c.fixb = 0xffffffu; }
        snprintf(c.name, sizeof(c.name), "t%s-%u%u%u-%u", format[c.psm], (unsigned int)c.eq, (unsigned int)c.sf,
                 (unsigned int)c.df, (unsigned int)c.k);
        ok = gq_cell(&c);
    }
    return ok;
}
#endif

#if GQ_PART(GE_CASE_EXACT_RASTER)
/* A quad from (x0, y0) to (x1, y1) as a strip, colour a on the left and b on the right. */
static void gq_ramp(uint32_t a, uint32_t b, float x0, float y0, float x1, float y1, float za, float zb)
{
    const uint32_t first = s_gq_v;
    gq_vert(0.0f, 0.0f, a, x0, y0, za); gq_vert(0.0f, 0.0f, b, x1, y0, zb);
    gq_vert(0.0f, 0.0f, a, x0, y1, za); gq_vert(0.0f, 0.0f, b, x1, y1, zb);
    gq_prim(4u, first);
}

static int gq_run_raster(void)
{
    static const uint32_t fog[4] = {0xffff00u, 0x804001u, 0x7ffe80u, 0x000000u};
    static const float step[4] = {0.0f, 100.0f, 254.0f, 255.0f};
    static const float width[6] = {256.0f, 255.0f, 100.0f, 37.0f, 200.5f, 3.0f};
    char name[20];
    int ok = 1;
    s_gq_raw_left = GQ_RAW_BUDGET;
    for (uint32_t i = 0; i < 4u && ok; i++) {
        struct gq_cell c = gq_plain(GQ_FOG);
        c.fog = fog[i];
        snprintf(c.name, sizeof(c.name), "fog-%u", (unsigned int)i);
        ok = gq_cell(&c);
    }
    /* White under black fog, 256 sprites of one column: the fog value times 256 runs from step - 1/2 in 1/256 steps. */
    for (uint32_t i = 0; i < 4u && ok; i++) {
        gq_clear(1u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0);
        gq_transform(0);
        gq_w(0x1fu, 1); gq_w(0xcfu, 0); gq_w(0xcdu, 0); gq_wf(0xceu, 1.0f);
        for (uint32_t x = 0; x < GQ_N; x++) {
            const float z = (step[i] - 0.5f + (float)x / 256.0f) / 256.0f, x0 = (float)x / 128.0f - 1.0f;
            gq_vert(0.0f, 0.0f, 0xffffffffu, x0, -1.0f, z);
            gq_vert(0.0f, 0.0f, 0xffffffffu, x0 + 1.0f / 128.0f, -1.0f + 1.0f / 128.0f, z);
        }
        gq_prim(6u, 0);
        snprintf(name, sizeof(name), "fogs-%u", (unsigned int)i);
        ok = gq_raw(name, 3u, 256u, 0u, 1u);
    }
    /* Smooth shading along spans: R up, G down, B a short ramp; then a sloped line. Rows 2i. */
    if (ok) {
        gq_clear(16u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0x50u, 1);
        for (uint32_t i = 0; i < 6u; i++) gq_ramp(0xff14ff00u, 0xff2800ffu, i == 4u ? 0.5f : 0.0f, (float)(2u * i), width[i], (float)(2u * i + 1u), 0.0f, 0.0f);
        const uint32_t first = s_gq_v;
        gq_vert(0.0f, 0.0f, 0xff14ff00u, 0.0f, 12.5f, 0.0f); gq_vert(0.0f, 0.0f, 0xff2800ffu, 200.0f, 12.5f, 0.0f);
        gq_vert(0.0f, 0.0f, 0xff14ff00u, 0.0f, 13.5f, 0.0f); gq_vert(0.0f, 0.0f, 0xff2800ffu, 37.0f, 13.5f, 0.0f);
        gq_prim(1u, first);
        ok = gq_raw("gour-span", 3u, 256u, 0u, 14u);
    }
    for (uint32_t i = 0; i < 2u && ok; i++) {       /* one triangle in 64x64, its corners between pixels, wound both ways */
        gq_clear(64u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0x50u, 1);
        const float x[3] = {3.25f, 60.75f, 20.0f}, y[3] = {2.5f, 20.0f, 62.125f};
        const uint32_t col[3] = {0xff0000ffu, 0xff00ff00u, 0xffff0000u};
        for (uint32_t k = 0; k < 3u; k++) {
            const uint32_t v = i ? 2u - k : k;
            gq_vert(0.0f, 0.0f, col[v], x[v], y[v], 0.0f);
        }
        gq_prim(3u, 0);
        snprintf(name, sizeof(name), "gour-tri%u", (unsigned int)i);
        ok = gq_raw(name, 3u, 64u, 0u, 64u);
    }
    /* Transform mode with w = view z from 1 to 4 across the picture: is a colour interpolated over the screen or over w? */
    if (ok) {
        gq_clear(2u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0x50u, 1);
        gq_transform(1);
        const uint32_t a = 0xff14ff00u, b = 0xff2800ffu;
        gq_vert(0.0f, 0.0f, a, -1.0f, -1.0f, 1.0f); gq_vert(0.0f, 0.0f, b, 4.0f, -4.0f, 4.0f);
        gq_vert(0.0f, 0.0f, a, -1.0f, -0.984375f, 1.0f); gq_vert(0.0f, 0.0f, b, 4.0f, -3.9375f, 4.0f);
        gq_prim(4u, 0);
        ok = gq_raw("gourw", 3u, 256u, 0u, 1u);
    }
    /* A texture in perspective, nearest: R and G name the texel of a 256x256 texture, 64x64 pixels. */
    for (uint32_t y = 0; y < GQ_N; y++) {
        for (uint32_t x = 0; x < GQ_N; x++) s_gq.tex[y * GQ_N + x] = gq_rgba(x, y, 0u, 255u);
    }
    for (uint32_t i = 0; i < 2u && ok; i++) {
        static const float w[2][4] = {{1.0f, 4.0f, 1.0f, 4.0f}, {1.0f, 2.5f, 3.0f, 1.25f}};
        static const float px[4] = {0.0f, 64.0f, 0.0f, 64.0f}, py[4] = {0.0f, 0.0f, 64.0f, 64.0f};
        gq_clear(64u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_transform(1);
        for (uint32_t k = 0; k < 4u; k++) {
            const float z = w[i][k];
            gq_vert(k & 1u ? 1.0f : 0.0f, k & 2u ? 1.0f : 0.0f, 0xffffffffu, (px[k] / 128.0f - 1.0f) * z, (py[k] / 128.0f - 1.0f) * z, z);
        }
        gq_prim(4u, 0);
        snprintf(name, sizeof(name), "persp%u", (unsigned int)i);
        ok = gq_raw(name, 3u, 64u, 0u, 64u);
    }
    return ok;
}
#endif

#if PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS
/* One 64x64 picture of the 256x256 texture whose R and G name the texel, nearest and repeating, as a strip: corners in the
 * order upper left, upper right, lower left, lower right. w[0] 0: through mode, u and v in texels. */
struct gx_cell { const char *name; float w[4], u0, u1, v0, v1; };

static int gx_run(void)
{
    static const struct gx_cell cell[13] = {
        {"pw-16", {1.0f, 16.0f, 11.0f, 5.0f}, 0.0f, 1.0f, 0.0f, 1.0f},
        {"pw-64", {1.0f, 64.0f, 37.0f, 11.0f}, 0.0f, 1.0f, 0.0f, 1.0f},
        {"pw-1000", {1.0f, 1000.0f, 701.0f, 83.0f}, 0.0f, 1.0f, 0.0f, 1.0f},
        {"pw-floor", {30.0f, 30.0f, 1.0f, 1.0f}, 0.0f, 1.0f, 0.0f, 1.0f},
        {"pw-near", {0.015625f, 0.0390625f, 0.046875f, 0.01953125f}, 0.0f, 1.0f, 0.0f, 1.0f},
        {"pu-neg", {1.0f, 2.5f, 3.0f, 1.25f}, -1.0f, 1.0f, -0.75f, 0.5f},
        {"pu-8", {1.0f, 2.5f, 3.0f, 1.25f}, 0.0f, 8.0f, 0.0f, 3.0f},
        {"pu-100", {1.0f, 2.5f, 3.0f, 1.25f}, 100.0f, 101.0f, 0.0f, 100.0f},
        {"pu-narrow", {1.0f, 2.5f, 3.0f, 1.25f}, 5.25f, 5.75f, 0.5f, 0.75f},
        {"pa-1", {1.0f, 1.0f, 1.0f, 1.0f}, 0.0f, 0.7f, 0.1f, 0.9f},
        {"pa-3", {3.0f, 3.0f, 3.0f, 3.0f}, 0.0f, 0.7f, 0.1f, 0.9f},
        {"pa-thru", {0.0f, 0.0f, 0.0f, 0.0f}, 0.0f, 179.0f, 25.5f, 230.25f},
        {"pa-thru-neg", {0.0f, 0.0f, 0.0f, 0.0f}, -100.0f, 79.0f, 700.0f, 1000.0f},
    };
    int ok = 1;
    for (uint32_t y = 0; y < GQ_N; y++) {
        for (uint32_t x = 0; x < GQ_N; x++) s_gq.tex[y * GQ_N + x] = gq_rgba(x, y, 0u, 255u);
    }
    for (uint32_t i = 0; i < 13u && ok; i++) {
        const struct gx_cell *c = &cell[i];
        const int thru = c->w[0] == 0.0f;
        gq_clear(64u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0xc7u, 0);
        if (!thru) gq_transform(1);
        for (uint32_t k = 0; k < 4u; k++) {
            const float px = k & 1u ? 64.0f : 0.0f, py = k & 2u ? 64.0f : 0.0f, w = c->w[k];
            gq_vert(k & 1u ? c->u1 : c->u0, k & 2u ? c->v1 : c->v0, 0xffffffffu,
                    thru ? px : (px / 128.0f - 1.0f) * w, thru ? py : (py / 128.0f - 1.0f) * w, w);
        }
        gq_prim(4u, 0);
        ok = gq_raw(c->name, 3u, 64u, 0u, 64u);
    }
    /* Smooth triangles: the leftmost corner is the middle one, the lowest one, and one of two at the left. */
    for (uint32_t i = 0; i < 3u && ok; i++) {
        static const float x[3][3] = {{40.25f, 3.5f, 60.75f}, {45.5f, 60.25f, 2.75f}, {3.0f, 3.0f, 60.5f}};
        static const float y[3][3] = {{2.5f, 30.125f, 62.0f}, {1.75f, 20.5f, 61.875f}, {58.25f, 4.5f, 25.0f}};
        static const uint32_t col[3] = {0x100000ffu, 0xff00ff00u, 0x80ff0000u};
        char name[8];
        gq_clear(64u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0x50u, 1);
        for (uint32_t k = 0; k < 3u; k++) gq_vert(0.0f, 0.0f, col[k], x[i][k], y[i][k], 0.0f);
        gq_prim(3u, 0);
        snprintf(name, sizeof(name), "gt-%u", (unsigned int)i);
        ok = gq_raw(name, 3u, 64u, 0u, 64u);
    }
    if (ok) {       /* lines that run left: 200, 37 and 200 pixels, the last from between two pixels */
        static const float line[3][2] = {{200.0f, 0.0f}, {37.0f, 0.0f}, {200.5f, 0.5f}};
        gq_clear(8u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0x50u, 1);
        for (uint32_t i = 0; i < 3u; i++) {
            const float y = (float)(2u * i) + 0.5f;
            gq_vert(0.0f, 0.0f, 0xff14ff00u, line[i][0], y, 0.0f); gq_vert(0.0f, 0.0f, 0xff2800ffu, line[i][1], y, 0.0f);
        }
        gq_prim(1u, 0);
        ok = gq_raw("gl-left", 3u, 256u, 0u, 6u);
    }
    if (ok) {       /* lines down, up, and sloped in four directions */
        static const float line[6][4] = {{0.5f, 0.0f, 0.5f, 61.0f}, {2.5f, 61.0f, 2.5f, 0.0f}, {5.5f, 0.5f, 40.5f, 20.5f},
                                         {40.5f, 24.5f, 5.5f, 4.5f}, {44.5f, 2.5f, 60.5f, 60.5f}, {56.5f, 62.5f, 40.5f, 4.5f}};
        gq_clear(64u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0x50u, 1);
        for (uint32_t i = 0; i < 6u; i++) {
            gq_vert(0.0f, 0.0f, 0xff14ff00u, line[i][0], line[i][1], 0.0f);
            gq_vert(0.0f, 0.0f, 0xff2800ffu, line[i][2], line[i][3], 0.0f);
        }
        gq_prim(1u, 0);
        ok = gq_raw("gl-down", 3u, 64u, 0u, 64u);
    }
    if (ok) {       /* 64 squares, each upper left corner at a pixel's centre, w 3, 5 ... 129; the edge right and below is clear of one */
        gq_clear(64u);
        gq_begin(3u, 3u, 256u, 8u, 0u, 11u, 0u);
        gq_w(0x1eu, 0);
        gq_transform(1);
        for (uint32_t i = 0; i < 64u; i++) {
            const float w = (float)(2u * i + 3u), x = (float)(i % 8u * 8u) + 2.5f, y = (float)(i / 8u * 8u) + 2.5f;
            const uint32_t first = s_gq_v;
            for (uint32_t k = 0; k < 4u; k++) {
                const float px = x + (k & 1u ? 3.25f : 0.0f), py = y + (k & 2u ? 3.25f : 0.0f);
                gq_vert(0.0f, 0.0f, 0xffffffffu, (px / 128.0f - 1.0f) * w, (py / 128.0f - 1.0f) * w, w);
            }
            gq_prim(4u, first);
        }
        ok = gq_raw("pc", 3u, 64u, 0u, 64u);
    }
    return ok;
}
#endif

#if GQ_MENU
/* ---- Pictures in the menu ----
 * The cases ge-exact-prims and ge-depth-views draw only into rows 240 to 265 of the menu's second frame buffer (VRAM
 * 0x100000 to 0x10cfff), save them first and put them back. A frame of the menu also writes the 4 KiB guard after a
 * picture. So a picture counts when two draws with a clean guard gave the same pixels. */
#define GP_WORDS 12288u             /* the largest picture: 48 rows of 256 pixels */
#define GP_GUARD 1024u
#define GP_TRIES 60u

static uint32_t s_gp_px[2][GP_WORDS], s_gp_save[GP_WORDS + GP_GUARD];
static const uint32_t *s_gp;        /* the picture: 256 pixels a row */
static int s_gp_agree;              /* two clean draws agreed */

/* Draw the list until two clean draws agree. `before` gives the block's words before each draw, and `view` is the VRAM
 * view the picture is read through. Sets s_gp, and s_gq_out as gq_submit does, then [5] the draws and [6] the guard words
 * written in the last one. Returns 0 when the GE is still busy after a reset. */
static int gp_draw(const char *name, uint32_t words, uint32_t (*before)(uint32_t), uint32_t view)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    const uint32_t length = s_gq_n;
    uint32_t tries = 0, clean = 0, guard = 0;
    int go_on = 1;
    hle_step(name);
    s_gp_agree = 0;
    while (go_on && !s_gp_agree && tries < GP_TRIES) {
        uint32_t *const now = s_gp_px[clean & 1u];
        const uint32_t *const last = s_gp_px[(clean & 1u) ^ 1u];
        uint32_t differ = 0;
        for (uint32_t i = 0; i < words + GP_GUARD; i++) fb[i] = i < words ? before(i) : 0u;
        __asm__ volatile("sync" ::: "memory");
        s_gq_n = length;
        go_on = gq_submit(NULL);
        guard = 0;
        volatile const uint32_t *const from = (volatile const uint32_t *)(uintptr_t)GQ_VRAM((view << 20) + GQ_FB);
        for (uint32_t i = 0; i < words; i++) { now[i] = from[i]; differ += now[i] != last[i]; }
        for (uint32_t i = 0; i < GP_GUARD; i++) guard += fb[words + i] != 0u;
        tries++;
        s_gp = now;
        if (guard != 0u) continue;
        s_gp_agree = clean != 0u && differ == 0u;
        clean++;
    }
    s_gq_out[5] = tries;
    s_gq_out[6] = guard;
    return go_on;
}
#endif /* GQ_MENU */

#if PSP_ORACLE_CASE == GE_CASE_EXACT_PRIMS
/* ---- What a primitive draws where the renderers had to guess (PSP-GE-EXACT-008) ---- */
#define GP_COL 0x33204060u          /* clear mode: what the block holds before the draw, colour and depth */
#define GP_Z 0x12341234u
#define GP_ZB 0x00104000u           /* depth, 512 a row; read back at o ^ 0x2040, a 16-bit picture's place (PSP-VRAM-MIRROR-001) */

static uint32_t gp_black(uint32_t i) { (void)i; return 0u; }
static uint32_t gp_ground(uint32_t i) { return i < 4096u ? GP_COL : GP_Z; }

/* Draw the list, then write the picture's first record: the first five words of a raw cell,
 * the draws, the guard words written in the last one, and `depth` ? the depth values changed : the list's words. */
static int gp_show(const char *name, uint32_t result, uint32_t words, int depth)
{
    const uint32_t length = s_gq_n;
    uint32_t changed = 0;
    const int go_on = gp_draw(name, words, depth ? gp_ground : gp_black, 0u);
    for (uint32_t i = 8192u; depth && i < 2u * words; i++) {
        changed += (s_gp[i / 2u] >> (16u * (i & 1u)) & 0xffffu) != (GP_Z & 0xffffu);
    }
    s_gq_out[7] = depth ? changed : length;
    hle_record(name, go_on && !s_gp_agree ? "FAIL" : gq_status(), result, s_gq_out, 8);
    return go_on;
}

static void gp_rows(const char *name, uint32_t index)
{
    static char row[64];
    snprintf(row, sizeof(row), "%s-%u", name, (unsigned int)index);
    hle_record(row, "PASS", index, s_gq_row, 64);
}

/* nx-*: a strip of six vertices, columns 0, 32 and 64, smooth. Row 0 draws it in the first state, row 1 in the
 * second, and row 2 draws four vertices, changes the state, and goes on with a PRIM of type 7 (#5776). So the second
 * half of row 2 starts as row 0 does if the PSP keeps the earlier vertices as they were, and equals row 1 if it
 * transforms them again. */
enum { GP_LIT = 1u, GP_FOG = 2u, GP_TEX = 4u, GP_FLAT = 8u, GP_WHITE = 16u, GP_BIG = 32u, GP_MAP = 64u };
struct gp_next { char name[12]; uint8_t base; uint32_t w[2]; };

#define GP_F(cmd, bits) ((uint32_t)(cmd) << 24 | (bits) >> 8)       /* a command with a float, given by its bits */
static const struct gp_next gp_nexts[28] = {
    {"none", 0u, {0u, 0u}},
    {"lit-amb", GP_LIT, {0x5c0000ffu, 0u}}, {"lit-dif", GP_LIT, {0x90ff0000u, 0u}},
    {"lit-dir", GP_LIT, {GP_F(0x63u, 0x3f800000u), 0x65000000u}}, {"lit-one", GP_LIT, {0x18000000u, 0u}},
    {"lit-off", GP_LIT, {0x17000000u, 0u}}, {"lit-on", 0u, {0x17000001u, 0x18000001u}},
    {"mat-amb", GP_LIT, {0x55000040u, 0u}}, {"mat-emi", GP_LIT, {0x5400c000u, 0u}},
    {"mat-dif", GP_LIT, {0x56400000u, 0u}}, {"mat-src", GP_LIT, {0x53000001u, 0u}},
    {"fog-end", GP_FOG | GP_WHITE, {GP_F(0xcdu, 0xbf000000u), 0u}},
    {"fog-slope", GP_FOG | GP_WHITE, {GP_F(0xceu, 0x3e800000u), 0u}},
    {"fog-col", GP_FOG | GP_WHITE, {0xcf00ff00u, 0u}},
    {"fog-on", GP_WHITE, {0x1f000001u, 0u}}, {"fog-off", GP_FOG | GP_WHITE, {0x1f000000u, 0u}},
    {"tex-size", GP_TEX, {0xb8000505u, 0u}}, {"tex-small", GP_TEX | GP_BIG, {0xb8000404u, 0u}},
    {"tex-shift", GP_TEX, {GP_F(0x4au, 0x3e800000u), 0u}}, {"tex-scale", GP_TEX, {GP_F(0x48u, 0x3f000000u), 0u}},
    {"tex-map", GP_TEX, {0xc0000101u, 0u}}, {"tex-mtx", GP_TEX | GP_MAP, {0x40000009u, 0x41000000u}},
    {"tex-addr", GP_TEX, {0u, 0u}}, {"tex-on", 0u, {0x1e000001u, 0u}}, {"tex-off", GP_TEX, {0x1e000000u, 0u}},
    {"to-flat", 0u, {0x50000000u, 0u}}, {"to-smooth", GP_FLAT, {0x50000001u, 0u}},
    {"lit-flat", GP_LIT, {0x50000000u, 0x5c0000ffu}},
};

/* The state of a strip: everything a row of the table changes is set here again. */
static void gp_next_state(uint32_t base)
{
    static const float map[12] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.25f, 0.0f, 1.0f};
    const uint32_t lit = base & GP_LIT ? 1u : 0u, tex = GQ_PHYS(s_gq.tex);
    gq_w(0x50u, base & GP_FLAT ? 0u : 1u);
    gq_w(0x17u, lit); gq_w(0x18u, lit); gq_w(0x19u, 0); gq_w(0x1au, 0); gq_w(0x1bu, 0);
    gq_w(0x51u, 0); gq_w(0x53u, 0); gq_w(0x54u, 0x002000u); gq_w(0x55u, 0x0000ffu); gq_w(0x56u, 0xff0000u);
    gq_w(0x57u, 0); gq_w(0x58u, 0xffu); gq_w(0x5cu, 0x000080u); gq_w(0x5du, 0xffu); gq_w(0x5eu, 0); gq_w(0x5fu, 0);
    gq_w(0x63u, 0); gq_w(0x64u, 0); gq_wf(0x65u, 1.0f);
    gq_w(0x8fu, 0); gq_w(0x90u, 0x800000u); gq_w(0x91u, 0);
    gq_w(0x1fu, base & GP_FOG ? 1u : 0u); gq_w(0xcfu, 0x0000ffu); gq_w(0xcdu, 0); gq_wf(0xceu, 1.0f);
    gq_w(0x1eu, base & GP_TEX ? 1u : 0u);
    gq_w(0xa0u, tex); gq_w(0xa8u, (tex >> 8 & 0x000f0000u) | 64u);
    gq_w(0xb8u, base & GP_BIG ? 0x0505u : 0x0404u); gq_w(0xcbu, 0);
    gq_wf(0x48u, 1.0f); gq_wf(0x49u, 1.0f); gq_w(0x4au, 0); gq_w(0x4bu, 0); gq_w(0xc0u, base & GP_MAP ? 0x101u : 0u);
    gq_w(0x40u, 0);
    for (uint32_t i = 0; i < 12u; i++) gq_wf(0x41u, map[i]);
}

/* The state change of a row; `tex-addr`'s is another texture, whose address the table can't hold. */
static void gp_next_change(const struct gp_next *c)
{
    if (c->base == GP_TEX && c->w[0] == 0u) gq_w(0xa0u, GQ_PHYS(&s_gq.tex[64u * 32u]));
    for (uint32_t i = 0; i < 2u && c->w[i] != 0u; i++) gq_w(c->w[i] >> 24, c->w[i]);
}

static void gp_next_strip(const struct gp_next *c, uint32_t row)
{
    static const uint32_t col[3] = {0xff0000ffu, 0xff00ff00u, 0xffff0000u};
    const uint32_t at = GQ_PHYS(&s_gq.vtx[s_gq_v]);
    for (uint32_t k = 0; k < 6u; k++) {          /* 9 words: u, v, colour, normal to +z, position */
        uint32_t *o = &s_gq.vtx[s_gq_v];
        const float u = (float)(k / 2u) * 0.5f, x = (float)(k / 2u) * 0.25f - 1.0f;
        const float y = (float)(2u * row + (k & 1u) * 2u) / 128.0f - 1.0f;
        o[0] = gq_fbits(u); o[1] = gq_fbits(0.125f); o[2] = c->base & GP_WHITE ? 0xffffffffu : col[k / 2u];
        o[3] = 0u; o[4] = 0u; o[5] = gq_fbits(1.0f);
        o[6] = gq_fbits(x); o[7] = gq_fbits(y); o[8] = gq_fbits(0.75f);
        s_gq_v += 9u;
    }
    gp_next_state(c->base);
    if (row == 1u) gp_next_change(c);
    gq_w(0x12u, 0x000001ffu);
    gq_w(0x10u, at >> 8 & 0x000f0000u); gq_w(0x01u, at);
    gq_w(0x04u, 4u << 16 | (row == 2u ? 4u : 6u));
    if (row == 2u) {
        gp_next_change(c);
        gq_w(0x04u, 7u << 16 | 2u);
    }
}

static int gp_run_next(void)
{
    char name[16];
    for (uint32_t y = 0; y < 64u; y++) {         /* two textures of 32x32, 64 texels a row: R is 1 + the column */
        for (uint32_t x = 0; x < 64u; x++) s_gq.tex[y * 64u + x] = gq_rgba(x + 1u, y < 32u ? 0x40u : 0xc0u, y, 255u);
    }
    for (uint32_t i = 0; i < 28u; i++) {
        if (gq_late()) return 0;
        gq_begin(3u, 3u, 64u, 4u, 0u, 11u, 0u);
        gq_transform(0);
        for (uint32_t r = 0; r < 3u; r++) gp_next_strip(&gp_nexts[i], r);
        snprintf(name, sizeof(name), "nx-%s", gp_nexts[i].name);
        const int go_on = gp_show(name, i, 2048u, 0);
        for (uint32_t r = 0; r < 3u; r++) {
            memcpy(s_gq_row, &s_gp[512u * r], 256u);
            gp_rows(name, r);
        }
        if (!go_on) return 0;
    }
    return 1;
}

/* The mirrored 2D pictures of #6088. A texture of 32x32 whose R is 1 + the column and G 1 + the row. One cell is a scale
 * (texels on pixels) and a form. It draws eight places on the screen, 32 pixels apart, times eight in the texture, one
 * row or column of pixels each, and records the texel of every pixel, four to a word (0: not drawn). For the `-v` forms
 * the target's address moves up with each place, so that all eight columns of 32 rows land in the block. `turn-*`: one
 * sprite with only its x corners swapped, 32x32 pixels, R and G, two to a word. */
static const uint8_t gp_scale[6][2] = {{20u, 30u}, {4u, 6u}, {8u, 12u}, {16u, 12u}, {12u, 14u}, {8u, 4u}};
enum { GP_DOWN = 1u, GP_AHEAD = 2u, GP_SWAP = 4u, GP_STRIP = 8u, GP_XF = 16u };

static void gp_corner(uint32_t form, float u, float v, float x, float y)
{
    if (form & GP_XF) gq_vert(u / 32.0f, v / 32.0f, 0xffffffffu, x / 128.0f - 1.0f, y / 128.0f - 1.0f, 0.0f);
    else gq_vert(u, v, 0xffffffffu, x, y, 0.0f);
}

/* A picture from (x0, y0) to (x1, y1) with texture corners (u0, v0) and (u1, v1). */
static void gp_picture(uint32_t form, float u0, float v0, float u1, float v1, float x0, float y0, float x1, float y1)
{
    if (!(form & GP_STRIP)) {
        const int swap = (form & GP_SWAP) != 0u;
        gp_corner(form, swap ? u1 : u0, swap ? v1 : v0, swap ? x1 : x0, swap ? y1 : y0);
        gp_corner(form, swap ? u0 : u1, swap ? v0 : v1, swap ? x0 : x1, swap ? y0 : y1);
        return;
    }
    const uint32_t first = s_gq_v;
    gp_corner(form, u0, v0, x0, y0); gp_corner(form, u1, v0, x1, y0);
    gp_corner(form, u0, v1, x0, y1); gp_corner(form, u1, v1, x1, y1);
    gq_prim(4u, first);
}

static int gp_mirror(const char *kind, uint32_t form, uint32_t scale)
{
    char name[16];
    const float n = gp_scale[scale][0], px = gp_scale[scale][1];
    const int down = (form & GP_DOWN) != 0u;
    if (gq_late()) return 0;
    gq_begin(3u, 3u, 32u, 5u, 0u, 11u, 0u);
    gq_w(0xb8u, 0x0505u);
    if (form & GP_XF) gq_transform(0);
    for (uint32_t i = 0; i < 64u; i++) {
        const uint32_t place = i / 8u, top = 32u * place, first = s_gq_v;
        const float t = (float)(i % 8u), at = (float)(top + place % 3u), x = (float)i;
        const float a = form & GP_AHEAD ? t : t + n, b = form & GP_AHEAD ? t + n : t;
        if (down && i % 8u == 0u) {
            gq_w(0x9cu, GQ_FB - top * GQ_STRIDE * 4u);
            gq_w(0xd4u, top << 10); gq_w(0xd5u, (GQ_N - 1u) | (top + 31u) << 10);
        }
        if (down) gp_picture(form, 5.0f, a, 6.0f, b, x, at, x + 1.0f, at + px);
        else gp_picture(form, a, 5.0f, b, 6.0f, at, t, at + px, t + 1.0f);
        if (!(form & GP_STRIP)) gq_prim(6u, first);
    }
    snprintf(name, sizeof(name), "%s%u", kind, (unsigned int)scale);
    const int go_on = gp_show(name, gp_scale[scale][0] | (uint32_t)gp_scale[scale][1] << 16, down ? 8192u : 2048u, 0);
    for (uint32_t t = 0; t < 8u; t++) {
        memset(s_gq_row, 0, sizeof(s_gq_row));
        for (uint32_t i = 0; i < 256u; i++) {
            const uint32_t p = down ? s_gp[i % 32u * 256u + i / 32u * 8u + t] >> 8 : s_gp[t * 256u + i];
            s_gq_row[i / 4u] |= (p & 255u) << (8u * (i % 4u));
        }
        gp_rows(name, t);
    }
    return go_on;
}

static int gp_run_mirror(void)
{
    static const struct { char name[8]; uint8_t form, only; } kind[12] = {
        {"mir-u", 0u, 0u}, {"fwd-u", GP_AHEAD, 0u}, {"swp-u", GP_SWAP, 0u},
        {"tmir-u", GP_STRIP, 0u}, {"tfwd-u", GP_STRIP | GP_AHEAD, 0u},
        {"mir-v", GP_DOWN, 0u}, {"fwd-v", GP_DOWN | GP_AHEAD, 0u}, {"tmir-v", GP_DOWN | GP_STRIP, 0u},
        {"xmir-u", GP_XF, 1u}, {"xfwd-u", GP_XF | GP_AHEAD, 1u},
        {"xtmir-u", GP_XF | GP_STRIP, 1u}, {"xmir-v", GP_XF | GP_DOWN, 1u},
    };
    char name[16];
    for (uint32_t y = 0; y < 32u; y++) {
        for (uint32_t x = 0; x < 32u; x++) s_gq.tex[y * 32u + x] = gq_rgba(x + 1u, y + 1u, 0u, 255u);
    }
    for (uint32_t k = 0; k < 12u; k++) {
        for (uint32_t s = 0; s < 6u; s++) {
            if (kind[k].only && s != 0u && s != 3u) continue;      /* transform mode: two scales */
            if (!gp_mirror(kind[k].name, kind[k].form, s)) return 0;
        }
    }
    for (uint32_t s = 0; s < 5u; s++) {
        const float n = gp_scale[s][0], px = gp_scale[s][1];
        if (gq_late()) return 0;
        gq_begin(3u, 3u, 32u, 5u, 0u, 11u, 0u);
        gq_w(0xb8u, 0x0505u);
        gq_vert(3.0f, 2.0f, 0xffffffffu, 1.0f + px, 1.0f, 0.0f);
        gq_vert(3.0f + n, 2.0f + n, 0xffffffffu, 1.0f, 1.0f + px, 0.0f);
        gq_prim(6u, 0u);
        snprintf(name, sizeof(name), "turn-%u", (unsigned int)s);
        const int go_on = gp_show(name, gp_scale[s][0] | (uint32_t)gp_scale[s][1] << 16, 8192u, 0);
        for (uint32_t r = 0; r < 8u; r++) {
            memset(s_gq_row, 0, sizeof(s_gq_row));
            for (uint32_t i = 0; i < 128u; i++) {
                s_gq_row[i / 2u] |= (s_gp[(4u * r + i / 32u) * 256u + i % 32u] & 0xffffu) << (16u * (i % 2u));
            }
            gp_rows(name, r);
        }
        if (!go_on) return 0;
    }
    return 1;
}

#endif
#if PSP_ORACLE_CASE == GE_CASE_EXACT_PRIMS || PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS
/* The lines of #6057, each in a window of 16x16 pixels, coordinates in quarter pixels, blended so that a pixel drawn
 * twice shows: 32 lines, each also from its other end (windows 2i and 2i + 1), then eight strips, each also
 * backwards. A record holds two windows, a nibble per pixel: how often it was drawn. */
static const uint8_t gp_lines[32][4] = {
    {18, 16, 50, 48}, {16, 18, 48, 50}, {17, 15, 49, 47}, {19, 17, 51, 49}, {15, 17, 47, 49}, {17, 19, 49, 51},
    {18, 16, 41, 39}, {18, 16, 20, 18}, {50, 16, 18, 48}, {48, 18, 16, 50}, {49, 17, 17, 49}, {51, 15, 19, 47},
    {47, 19, 15, 51}, {50, 16, 27, 39}, {48, 26, 16, 26}, {48, 26, 16, 36}, {48, 26, 16, 16}, {26, 48, 26, 16},
    {49, 27, 16, 27}, {25, 19, 25, 52}, {49, 27, 16, 36}, {49, 27, 16, 18}, {25, 19, 36, 52}, {16, 25, 51, 25},
    {27, 52, 27, 17}, {16, 16, 51, 25}, {16, 36, 51, 25}, {36, 52, 27, 17}, {18, 16, 50, 32}, {18, 16, 50, 20},
    {18, 18, 50, 50}, {16, 16, 48, 48},
};
#endif
#if PSP_ORACLE_CASE == GE_CASE_EXACT_PRIMS
static const uint8_t gp_strips[8][10] = {        /* pairs of x and y; 0, 0 ends a strip */
    {48, 26, 32, 26, 16, 26}, {60, 27, 49, 27, 16, 27}, {16, 25, 51, 25, 60, 25}, {18, 16, 34, 32, 50, 48},
    {18, 16, 34, 32, 50, 16}, {16, 18, 32, 34, 48, 18}, {34, 12, 54, 32, 34, 52, 14, 32, 34, 12}, {50, 48, 34, 32, 18, 48},
};

static int gp_run_lines(void)
{
    static const char *const name[4] = {"ln-thru-a", "ln-thru-b", "ln-xf-a", "ln-xf-b"};
    for (uint32_t part = 0; part < 4u; part++) {
        const uint32_t from = part & 1u ? 48u : 0u, count = part & 1u ? 32u : 48u;
        if (gq_late()) return 0;
        gq_begin(3u, 3u, 64u, 4u, 0u, 11u, 0u);
        gq_w(0x1eu, 0); gq_w(0xd5u, (GQ_N - 1u) | (count - 1u) << 10);
        if (part & 2u) gq_transform(0);
        gq_w(0x21u, 1); gq_w(0xdfu, 0xaau); gq_w(0xe0u, 0xffffffu); gq_w(0xe1u, 0xffffffu);    /* source + what is there */
        for (uint32_t w = from; w < from + count; w++) {
            const uint8_t *const p = w < 64u ? gp_lines[w / 2u] : gp_strips[(w - 64u) / 2u];
            const uint32_t at = w - from, first = s_gq_v;
            uint32_t points = 2u;
            if (w >= 64u) for (points = 0; points < 5u && (p[2u * points] | p[2u * points + 1u]) != 0u; ) points++;
            for (uint32_t i = 0; i < points; i++) {
                const uint32_t k = w & 1u ? points - 1u - i : i;
                const float x = (float)(at % 16u * 16u) + (float)p[2u * k] / 4.0f;
                const float y = (float)(at / 16u * 16u) + (float)p[2u * k + 1u] / 4.0f;
                if (part & 2u) gq_vert(0.0f, 0.0f, 0xff404040u, x / 128.0f - 1.0f, y / 128.0f - 1.0f, 0.0f);
                else gq_vert(0.0f, 0.0f, 0xff404040u, x, y, 0.0f);
            }
            gq_prim(w < 64u ? 1u : 2u, first);
        }
        const int go_on = gp_show(name[part], count, count * 256u, 0);
        for (uint32_t w = 0; w < count; w++) {
            if (!(w & 1u)) memset(s_gq_row, 0, sizeof(s_gq_row));
            for (uint32_t i = 0; i < 256u; i++) {
                const uint32_t p = s_gp[(w / 16u * 16u + i / 16u) * 256u + w % 16u * 16u + i % 16u] & 255u;
                s_gq_row[(w & 1u) * 32u + i / 8u] |= (p + 16u) / 64u << (4u * (i % 8u));
            }
            if (w & 1u) gp_rows(name[part], w / 2u);
        }
        if (!go_on) return 0;
    }
    return 1;
}

/* Clear mode (#3249): a line, two points, a sprite and a triangle, each in 20 states in a window of 16x8 pixels over
 * GP_COL and GP_Z; the draw has colour 0x80c0a0, alpha 0x5a and depth 0x5678. States 0 to 7:
 * CLEAR with none, colour, alpha, colour and alpha, depth, depth and colour, depth and alpha, all, and no test. 8 to 19,
 * all three: depth test never; stencil test never, which zeroes; alpha test never; colour test never; all four;
 * depth writes off; a pixel mask; blending; a texture; the logic op no-op; clear mode off with every test
 * passing, stencil replaced and depth written, as a control; two colours, smooth.
 * Records: `cl-<kind>`, `-cN` two a window: its pixels, `-zN` one a window: its depth, two values to a word. */
static void gp_clear_state(uint32_t s)
{
    const uint32_t flags = s < 8u ? ((s & 4u) << 8 | (s & 3u) << 8) : 0x700u;
    const int all = s == 12u, off = s == 18u;
    gq_w(0xd3u, off ? 0u : 1u | flags);
    gq_w(0x23u, s == 8u || all || off); gq_w(0xdeu, off ? 1u : 0u);
    gq_w(0x24u, s == 9u || all || off); gq_w(0xdcu, 0x00ff5a00u | (off ? 1u : 0u)); gq_w(0xddu, off ? 0x020202u : 1u);
    gq_w(0x22u, s == 10u || all); gq_w(0xdbu, 0x00ff0000u);
    gq_w(0x27u, s == 11u || all); gq_w(0xd8u, 0); gq_w(0xd9u, 0); gq_w(0xdau, 0xffffffu);
    gq_w(0xe7u, s == 13u); gq_w(0xe8u, s == 14u ? 0x0000ffu : 0u); gq_w(0xe9u, s == 14u ? 0x0fu : 0u);
    gq_w(0x21u, s == 15u); gq_w(0xdfu, 0xaau); gq_w(0xe0u, 0xffffffu); gq_w(0xe1u, 0xffffffu);
    gq_w(0x1eu, s == 16u); gq_w(0x28u, s == 17u); gq_w(0xe6u, 5u); gq_w(0x50u, s == 19u);
}

static int gp_run_clear(void)
{
    static const char *const kind[4] = {"cl-line", "cl-point", "cl-spr", "cl-tri"};
    static const uint8_t prim[4] = {1u, 0u, 6u, 3u}, corners[4] = {2u, 2u, 2u, 3u};
    static const float at[4][6] = {{2.5f, 3.5f, 13.5f, 3.5f, 0.0f, 0.0f}, {5.5f, 3.5f, 9.5f, 4.5f, 0.0f, 0.0f},
                                   {2.0f, 2.0f, 14.0f, 5.0f, 0.0f, 0.0f}, {2.0f, 1.0f, 14.0f, 1.0f, 2.0f, 7.0f}};
    static char row[40];
    for (uint32_t i = 0; i < 64u * 32u; i++) s_gq.tex[i] = 0xff102030u;
    for (uint32_t k = 0; k < 4u; k++) {
        if (gq_late()) return 0;
        gq_begin(3u, 3u, 64u, 4u, 0u, 11u, 0u);
        gq_w(0x9eu, GP_ZB); gq_w(0x9fu, 512u); gq_w(0xd5u, (GQ_N - 1u) | 15u << 10);
        for (uint32_t s = 0; s < 20u; s++) {
            const uint32_t first = s_gq_v;
            gp_clear_state(s);
            for (uint32_t i = 0; i < corners[k]; i++) {
                gq_vert(4.0f * (float)i, 1.0f, s == 19u && i == 0u ? 0x20102030u : 0x5a80c0a0u,
                        (float)(s % 16u * 16u) + at[k][2u * i], (float)(s / 16u * 8u) + at[k][2u * i + 1u], 22136.0f);
            }
            gq_prim(prim[k], first);
        }
        gq_w(0xd3u, 0);
        const int go_on = gp_show(kind[k], prim[k], 8192u, 1);
        for (uint32_t s = 0; s < 40u; s++) {
            for (uint32_t i = 0; i < 64u; i++) {
                s_gq_row[i] = s_gp[(s / 32u * 8u + (s & 1u) * 4u + i / 16u) * 256u + s / 2u % 16u * 16u + i % 16u];
            }
            snprintf(row, sizeof(row), "%s-c", kind[k]);
            gp_rows(row, s);
        }
        for (uint32_t s = 0; s < 20u; s++) {
            memset(s_gq_row, 0, sizeof(s_gq_row));
            for (uint32_t i = 0; i < 128u; i++) {
                const uint32_t o = ((s / 16u * 8u + i / 16u) * 1024u + (s % 16u * 16u + i % 16u) * 2u) ^ 0x2040u;
                s_gq_row[i / 2u] |= (s_gp[4096u + o / 4u] >> (8u * (o & 2u)) & 0xffffu) << (16u * (i & 1u));
            }
            snprintf(row, sizeof(row), "%s-z", kind[k]);
            gp_rows(row, s);
        }
        if (!go_on) return 0;
    }
    return 1;
}

#endif /* GE_CASE_EXACT_PRIMS */

#if PSP_ORACLE_CASE == GE_CASE_DEPTH_VIEWS
/* ---- Where the GE keeps depth, and what it reaches through the VRAM views (PSP-GE-DEPTHMAP-001) ----
 * Beside a 16-bit picture depth lies at its linear offset XOR 0x2040 (PSP-VRAM-MIRROR-001). Beside an 8888 picture
 * ge-exact-prims found it in the order of the CPU's 0x04600000 view: bits 5 to 9 turned left by one first. Here every
 * pixel or texel of a 16 KiB block has a number of its own, row by row from 0, so that the place of each shows. The
 * blocks are A (0x100000), B (0x104000) and C (0x108000); both orders stay inside such a block.
 *
 *   cpu-v<view>             the CPU reads block B through 0x04<view>00000; word n of B holds n.
 *   dz-<format>[-<how>]     points write depth n + 1 beside a picture of that format: 16 rows of 512 at C; w256: 32 rows of
 *                           256; b13: 8 rows from 0x106000 on; v<view>: the depth address lies in that view.
 *   tx-<format>[-s]-v<view> a sprite copies B to A, one texel to a pixel, with the texture's address in that view; -s: swizzled.
 *   fb-<format>-v<view>     the same copy with the picture's address in that view.
 *
 * `<cell>`: the first five words of a raw cell, the draws, the guard words written in the last one, how many numbers
 * there are, how many were found, how many of those twice, how many lie where the places of 0 and of their single bits
 * put them (XOR), and those places: of 0, 1, 2, 4 to 4096. A place counts halfwords from 0x100000 on; 0xffff: none.
 * `<cell>-at`: the places of 128 numbers, dv_pick's, two to a word. The cells that write through a view run only
 * when cpu-v<view> found every word: with 4 MiB of VRAM in use the views may be memory of the menu's. */
#define DV_WORDS 4096u                  /* a block */
#define DV_NONE 0xffffu
#define DV_MARK 0x5au                   /* the blue of an 8888 pixel that holds a number */

static uint16_t s_dv_at[2u * DV_WORDS];
static uint32_t s_dv_found, s_dv_twice;

static uint32_t dv_empty(uint32_t i) { (void)i; return 0xeeeeeeeeu; }

/* Block B, its halfwords or its words numbered. */
static uint32_t dv_halves(uint32_t i)
{
    const uint32_t n = 2u * (i % DV_WORDS);
    return i / DV_WORDS == 1u ? n | (n + 1u) << 16 : 0xeeeeeeeeu;
}

static uint32_t dv_whole(uint32_t i)
{
    return i / DV_WORDS == 1u ? DV_MARK << 16 | i % DV_WORDS : 0xeeeeeeeeu;
}

/* The number in pixel i of the picture at word `from`. */
static uint32_t dv_number(uint32_t from, uint32_t i, uint32_t wide)
{
    if (!wide) return s_gp[from + i / 2u] >> (16u * (i & 1u)) & 0xffffu;
    return (s_gp[from + i] >> 16 & 255u) == DV_MARK ? s_gp[from + i] & 0xffffu : DV_NONE;
}

static void dv_put(uint32_t n, uint32_t count, uint32_t place)
{
    if (n >= count) return;
    if (s_dv_at[n] == DV_NONE) s_dv_found++;
    else s_dv_twice++;
    s_dv_at[n] = (uint16_t)place;
}

static void dv_forget(void)
{
    memset(s_dv_at, 0xff, sizeof(s_dv_at));
    s_dv_found = s_dv_twice = 0;
}

static uint32_t dv_pick(uint32_t i, uint32_t count)
{
    const uint32_t step = count / 128u;
    return i * step + i * 37u % step;
}

static void dv_record(const char *name, const char *status, uint32_t count)
{
    static char row[24];
    uint32_t w[25], fits = 0;
    for (uint32_t n = 0; n < count; n++) {
        uint32_t want = s_dv_at[0];
        for (uint32_t b = 1; b < count; b <<= 1) want ^= n & b ? s_dv_at[b] ^ s_dv_at[0] : 0u;
        fits += s_dv_at[n] != DV_NONE && s_dv_at[n] == want;
    }
    memcpy(w, s_gq_out, 7u * sizeof(w[0]));
    w[7] = count; w[8] = s_dv_found; w[9] = s_dv_twice; w[10] = fits; w[11] = s_dv_at[0];
    for (uint32_t b = 0; b < 13u; b++) w[12u + b] = 1u << b < count ? s_dv_at[1u << b] : DV_NONE;
    hle_record(name, status, count, w, 25);
    for (uint32_t i = 0; i < 64u; i++) {
        s_gq_row[i] = s_dv_at[dv_pick(2u * i, count)] | (uint32_t)s_dv_at[dv_pick(2u * i + 1u, count)] << 16;
    }
    snprintf(row, sizeof(row), "%s-at", name);
    hle_record(row, status, count, s_gq_row, 64);
}

static const char *dv_status(int go_on)
{
    return go_on && !s_gp_agree ? "FAIL" : gq_status();
}

static int dv_cpu(const char *name, uint32_t view)
{
    if (gq_late()) return 0;
    gq_begin(3u, 3u, 64u, 6u, 0u, 11u, 0u);     /* a list that draws nothing */
    const int go_on = gp_draw(name, GP_WORDS, dv_whole, view);
    dv_forget();
    for (uint32_t i = 0; i < DV_WORDS; i++) {
        const uint32_t n = dv_number(DV_WORDS, i, 1u);
        if (n < DV_WORDS) dv_put(i, DV_WORDS, 2u * (DV_WORDS + n));
    }
    dv_record(name, dv_status(go_on), DV_WORDS);
    return go_on;
}

struct dv_depth { char name[13]; uint8_t psm; uint16_t width, rows; uint32_t zbp; };

static int dv_depth(const struct dv_depth *c)
{
    const uint32_t count = (uint32_t)c->width * c->rows, at = GQ_PHYS(s_gq.vtx);
    if (gq_late()) return 0;
    gq_begin(c->psm, 3u, 64u, 6u, 0u, 11u, 0u);
    gq_w(0x9du, c->width); gq_w(0x9eu, c->zbp); gq_w(0x9fu, c->width);
    gq_w(0x16u, 511u | 511u << 10); gq_w(0xd5u, 511u | 511u << 10);
    gq_w(0x1eu, 0); gq_w(0x23u, 1); gq_w(0xdeu, 1); gq_w(0xe7u, 0);
    gq_w(0x12u, 0x00800180u);           /* through, float position */
    for (uint32_t n = 0; n < count; n++) {
        s_gq.vtx[3u * n] = gq_fbits((float)(n % c->width) + 0.5f);
        s_gq.vtx[3u * n + 1u] = gq_fbits((float)(n / c->width) + 0.5f);
        s_gq.vtx[3u * n + 2u] = gq_fbits((float)(n + 1u));
    }
    gq_w(0x10u, at >> 8 & 0x000f0000u); gq_w(0x01u, at); gq_w(0x04u, count);
    const int go_on = gp_draw(c->name, GP_WORDS, dv_empty, 0u);
    dv_forget();
    for (uint32_t i = count << (c->psm == 3u); i < 2u * GP_WORDS; i++) {     /* past the picture */
        dv_put(dv_number(0u, i, 0u) - 1u, count, i);
    }
    dv_record(c->name, dv_status(go_on), count);
    return go_on;
}

static int dv_copy(const char *name, uint32_t psm, uint32_t swizzled, uint32_t tex_view, uint32_t fb_view)
{
    const uint32_t wide = psm == 3u, width = wide ? 64u : 128u, count = width * 64u;
    const uint32_t tex = 0x04000000u | tex_view << 20 | (GQ_FB + 4u * DV_WORDS);
    if (gq_late()) return 0;
    gq_begin(psm, psm, width, wide ? 6u : 7u, 0u, 11u, 0u);
    gq_w(0x9cu, fb_view << 20 | GQ_FB); gq_w(0x9du, width);
    gq_w(0xa0u, tex); gq_w(0xa8u, (tex >> 8 & 0x000f0000u) | width); gq_w(0xc2u, swizzled);
    gq_vert(0.0f, 0.0f, 0xffffffffu, 0.0f, 0.0f, 0.0f);
    gq_vert((float)width, 64.0f, 0xffffffffu, (float)width, 64.0f, 0.0f);
    gq_prim(6u, 0u);
    const int go_on = gp_draw(name, GP_WORDS, wide ? dv_whole : dv_halves, 0u);
    dv_forget();
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t n = dv_number(0u, i, wide);
        if (fb_view != 0u) dv_put(n, count, i << wide);                               /* pixel n lies at i */
        else if (n < count) dv_put(i, count, 2u * DV_WORDS + (n << wide));            /* texel i came from n */
    }
    dv_record(name, dv_status(go_on), count);
    return go_on;
}

static int dv_run(void)
{
    static const struct dv_depth depth[10] = {
        {"dz-565", 0u, 512u, 16u, 0x108000u}, {"dz-5551", 1u, 512u, 16u, 0x108000u},
        {"dz-4444", 2u, 512u, 16u, 0x108000u}, {"dz-8888", 3u, 512u, 16u, 0x108000u},
        {"dz-565-w256", 0u, 256u, 32u, 0x108000u}, {"dz-8888-w256", 3u, 256u, 32u, 0x108000u},
        {"dz-8888-b13", 3u, 512u, 8u, 0x106000u},
        {"dz-565-v2", 0u, 512u, 16u, 0x308000u}, {"dz-8888-v2", 3u, 512u, 16u, 0x308000u},
        {"dz-8888-v6", 3u, 512u, 16u, 0x708000u},
    };
    static const char *const format[4] = {"565", "", "", "8888"};
    static char name[16];
    const uint32_t vram[2] = {(uint32_t)(uintptr_t)sceGeEdramGetAddr(), sceGeEdramGetSize()};
    uint32_t mirror = 0;                /* bit v: view v shows all of block B */
    hle_record("vram", "PASS", 0, vram, 2);
    for (uint32_t view = 2; view < 8u; view += 2u) {
        snprintf(name, sizeof(name), "cpu-v%u", (unsigned int)view);
        if (!dv_cpu(name, view)) return 0;
        mirror |= (uint32_t)(s_dv_found == DV_WORDS) << view;
    }
    for (uint32_t i = 0; i < 7u; i++) {
        if (!dv_depth(&depth[i])) return 0;
    }
    for (uint32_t i = 0; i < 16u; i++) {
        const uint32_t psm = i & 8u ? 3u : 0u, swizzled = i >> 2 & 1u, view = 2u * (i & 3u);
        snprintf(name, sizeof(name), "tx-%s%s-v%u", format[psm], swizzled ? "-s" : "", (unsigned int)view);
        if (!dv_copy(name, psm, swizzled, view, 0u)) return 0;
    }
    for (uint32_t i = 0; i < 7u; i++) {
        const uint32_t psm = i & 1u ? 3u : 0u, view = i < 3u ? depth[7u + i].zbp >> 20 & 6u : i < 5u ? 2u : 6u;
        if (i < 3u) snprintf(name, sizeof(name), "%s", depth[7u + i].name);
        else snprintf(name, sizeof(name), "fb-%s-v%u", format[psm], (unsigned int)view);
        if (mirror >> view & 1u) {
            if (!(i < 3u ? dv_depth(&depth[7u + i]) : dv_copy(name, psm, 0u, 0u, view))) return 0;
        } else {
            memset(s_gq_out, 0, sizeof(s_gq_out));
            dv_forget();
            dv_record(name, "SKIP", DV_WORDS);
        }
    }
    return 1;
}
#endif /* GE_CASE_DEPTH_VIEWS */

#if PSP_ORACLE_CASE == GE_CASE_REGION
/* ---- Where a drawing region that does not start at 0 puts its pixels (PSP-GE-REGION-001, #5717) ----
 * PSP-GE-FAMILY-002 has the rule of REGION1 for an 8888 picture 64 pixels wide, without depth: up by the start's y,
 * left by its x rounded up to a multiple of 4, columns mirrored in fours when x is odd, and the group of four that x
 * cuts at the right edge, 15 rows further down. These cells ask for other widths and pixel formats, for more rows and
 * larger starts, for the depth buffer, and for what a blend and the depth test read.
 *
 * A cell draws 64x48 pixels from (start x & ~31, start y & ~15) on. Pixel i, row by row from 0, has the number i + 1:
 * as its colour, four bits at the top of R, of G and of B, and where depth is written as its depth. Before the list
 * VRAM holds 0 or a pattern; after it all of VRAM from 0xc0000 on is searched for the colours and all of it below for
 * the depths. A pixel's way is its place in its buffer, counted in pixels, less the place y * width + x that it has
 * with a start of 0.
 *
 *   <format>-<width>-<x>-<y>    one textured sprite, its picture <width> pixels wide, REGION1 (x, y)
 *   tri-, dot-                  two textured triangles; 3072 points
 *   add-                        added one to one to a pattern (rg_hash of the place) in the low four bits of R, G and B
 *   z<w>-, c<w>-                3072 sprites of one pixel, w depths a row, written under ALWAYS; in clear mode
 *   t<w>-                       the sprite at depth 0x4000 under GEQUAL over 0 and 0x8000 (bit 0 of rg_hash)
 *
 * `<cell>`: the first six words of a raw cell; the halfwords below 0xc0000 that changed, where no depth is written; for
 * add- the pixels that read the pattern where they were written, and those that read it at y * width + x; then the
 * look: pixels found, those found twice, the first such number and its second place, places that hold no number, the
 * ways, the pixels of ways past the 15th, and those 15 ways. `<cell>-m0` to -m5: the way of each pixel, eight rows a
 * record, a nibble each, the leftmost in the low bits: 0 not found, 1 to 15 the way. Where depth is written also
 * `<cell>-z`, the look of the depths, and `<cell>-z0` to -z5. */

#define RG_FB 0x00100000u
#define RG_ZB 0x00080000u
#define RG_SPLIT 0x000c0000u        /* colours from here on, depths below */
#define RG_VRAM 0x00200000u
#define RG_COLS 64u
#define RG_ROWS 48u
#define RG_N (RG_COLS * RG_ROWS)
#define RG_WAYS 15u
#define RG_NOWHERE INT32_MIN

enum { RG_SPRITE, RG_TRI, RG_DOT, RG_ADD, RG_Z, RG_CLEAR, RG_TEST };
struct rg_cell {
    char name[20];
    uint8_t kind, psm;
    uint16_t width, depth_width, x, y;
};
struct rg_look {
    uint32_t found, twice, twice_number, twice_place, other, ways, more;
    int32_t way[RG_WAYS];
};
#define RG_LOOK_WORDS (sizeof(struct rg_look) / 4u)

#define RG_CELLS 58
static const struct rg_cell rg_cells[RG_CELLS] = {
    {"8888-512-0-0", RG_SPRITE, 3, 512, 0, 0, 0}, {"565-512-0-0", RG_SPRITE, 0, 512, 0, 0, 0},
    {"8888-128-0-4", RG_SPRITE, 3, 128, 0, 0, 4}, {"8888-128-8-0", RG_SPRITE, 3, 128, 0, 8, 0},
    {"8888-128-17-3", RG_SPRITE, 3, 128, 0, 17, 3}, {"8888-128-18-0", RG_SPRITE, 3, 128, 0, 18, 0},
    {"8888-128-19-9", RG_SPRITE, 3, 128, 0, 19, 9}, {"8888-256-0-4", RG_SPRITE, 3, 256, 0, 0, 4},
    {"8888-256-8-0", RG_SPRITE, 3, 256, 0, 8, 0}, {"8888-256-17-3", RG_SPRITE, 3, 256, 0, 17, 3},
    {"8888-256-18-0", RG_SPRITE, 3, 256, 0, 18, 0}, {"8888-256-19-9", RG_SPRITE, 3, 256, 0, 19, 9},
    {"8888-512-0-4", RG_SPRITE, 3, 512, 0, 0, 4}, {"8888-512-8-0", RG_SPRITE, 3, 512, 0, 8, 0},
    {"8888-512-17-3", RG_SPRITE, 3, 512, 0, 17, 3}, {"8888-512-18-0", RG_SPRITE, 3, 512, 0, 18, 0},
    {"8888-512-19-9", RG_SPRITE, 3, 512, 0, 19, 9}, {"8888-64-18-3", RG_SPRITE, 3, 64, 0, 18, 3},
    {"8888-64-19-9", RG_SPRITE, 3, 64, 0, 19, 9}, {"8888-128-66-16", RG_SPRITE, 3, 128, 0, 66, 16},
    {"8888-512-70-20", RG_SPRITE, 3, 512, 0, 70, 20}, {"8888-512-131-33", RG_SPRITE, 3, 512, 0, 131, 33},
    {"8888-512-1-17", RG_SPRITE, 3, 512, 0, 1, 17}, {"8888-192-19-9", RG_SPRITE, 3, 192, 0, 19, 9},
    {"8888-480-18-3", RG_SPRITE, 3, 480, 0, 18, 3}, {"565-64-8-4", RG_SPRITE, 0, 64, 0, 8, 4},
    {"565-64-18-0", RG_SPRITE, 0, 64, 0, 18, 0}, {"565-64-19-9", RG_SPRITE, 0, 64, 0, 19, 9},
    {"565-128-8-4", RG_SPRITE, 0, 128, 0, 8, 4}, {"565-128-18-0", RG_SPRITE, 0, 128, 0, 18, 0},
    {"565-128-19-9", RG_SPRITE, 0, 128, 0, 19, 9}, {"565-256-8-4", RG_SPRITE, 0, 256, 0, 8, 4},
    {"565-256-18-0", RG_SPRITE, 0, 256, 0, 18, 0}, {"565-256-19-9", RG_SPRITE, 0, 256, 0, 19, 9},
    {"565-512-8-4", RG_SPRITE, 0, 512, 0, 8, 4}, {"565-512-18-0", RG_SPRITE, 0, 512, 0, 18, 0},
    {"565-512-19-9", RG_SPRITE, 0, 512, 0, 19, 9}, {"565-480-17-5", RG_SPRITE, 0, 480, 0, 17, 5},
    {"5551-64-18-3", RG_SPRITE, 1, 64, 0, 18, 3}, {"5551-512-19-9", RG_SPRITE, 1, 512, 0, 19, 9},
    {"4444-64-18-3", RG_SPRITE, 2, 64, 0, 18, 3}, {"4444-512-19-9", RG_SPRITE, 2, 512, 0, 19, 9},
    {"tri-8888-64-18-3", RG_TRI, 3, 64, 0, 18, 3}, {"tri-8888-512-19-9", RG_TRI, 3, 512, 0, 19, 9},
    {"dot-8888-512-19-9", RG_DOT, 3, 512, 0, 19, 9}, {"add-8888-64-18-3", RG_ADD, 3, 64, 0, 18, 3},
    {"add-8888-512-19-9", RG_ADD, 3, 512, 0, 19, 9}, {"z512-8888-512-0-0", RG_Z, 3, 512, 512, 0, 0},
    {"z512-565-512-0-0", RG_Z, 0, 512, 512, 0, 0}, {"z512-8888-512-19-9", RG_Z, 3, 512, 512, 19, 9},
    {"z512-565-512-19-9", RG_Z, 0, 512, 512, 19, 9}, {"z512-8888-256-18-3", RG_Z, 3, 256, 512, 18, 3},
    {"z256-565-256-8-4", RG_Z, 0, 256, 256, 8, 4}, {"z64-8888-64-18-3", RG_Z, 3, 64, 64, 18, 3},
    {"c64-8888-64-18-3", RG_CLEAR, 3, 64, 64, 18, 3}, {"c512-8888-512-19-9", RG_CLEAR, 3, 512, 512, 19, 9},
    {"t64-8888-64-18-3", RG_TEST, 3, 64, 64, 18, 3}, {"t512-8888-512-19-9", RG_TEST, 3, 512, 512, 19, 9},
};

static int32_t s_rg_at[RG_N];
static uint32_t s_rg_map[RG_N / 8u];

static uint32_t rg_hash(uint32_t place)
{
    return place * 2654435761u >> 20;
}

static uint32_t rg_pattern(uint32_t place)
{
    const uint32_t h = rg_hash(place);
    return (h & 15u) | (h >> 4 & 15u) << 8 | h >> 8 << 16;
}

static uint32_t rg_colour(uint32_t n)
{
    return 0xff000000u | (n & 15u) << 4 | (n >> 4 & 15u) << 12 | (n >> 8 & 15u) << 20;
}

static uint32_t rg_number(uint32_t psm, uint32_t p)
{
    if (psm == 0u) return (p >> 1 & 15u) | (p >> 7 & 15u) << 4 | (p >> 12 & 15u) << 8;
    if (psm == 1u) return (p >> 1 & 15u) | (p >> 6 & 15u) << 4 | (p >> 11 & 15u) << 8;
    if (psm == 2u) return p & 0xfffu;
    return (p >> 4 & 15u) | (p >> 12 & 15u) << 4 | (p >> 20 & 15u) << 8;
}

/* Depth in its own order: that of the 0x04600000 view beside an 8888 picture, of 0x04200000 beside the others
 * (PSP-GE-DEPTHMAP-001). */
static volatile uint16_t *rg_depth(const struct rg_cell *c)
{
    return (volatile uint16_t *)(uintptr_t)GQ_VRAM(c->psm == 3u ? 0x00600000u : 0x00200000u);
}

static uint32_t rg_place(const struct rg_cell *c, uint32_t width, uint32_t i)
{
    return ((c->y & ~15u) + i / RG_COLS) * width + (c->x & ~31u) + i % RG_COLS;
}

static void rg_before(const struct rg_cell *c)
{
    volatile uint32_t *const vram = (volatile uint32_t *)(uintptr_t)GQ_VRAM(0u);
    volatile uint16_t *const depth = rg_depth(c);
    for (uint32_t i = 0; i < RG_VRAM / 4u; i++) {
        vram[i] = c->kind == RG_ADD && i >= RG_SPLIT / 4u ? rg_pattern(i - RG_FB / 4u) : 0u;
    }
    for (uint32_t i = 0; c->kind == RG_TEST && i < RG_SPLIT / 2u; i++) {
        depth[i] = (uint16_t)((rg_hash(i - RG_ZB / 2u) & 1u) << 15);
    }
    __asm__ volatile("sync" ::: "memory");
}

/* A vertex of the 3072 points and one-pixel sprites: 8888 colour, 16-bit x, y and z. */
static void rg_dot(uint32_t n, uint32_t x, uint32_t y)
{
    if (s_gq_v + 3u > GQ_VTX_WORDS) return;
    s_gq.vtx[s_gq_v++] = rg_colour(n);
    s_gq.vtx[s_gq_v++] = x | y << 16;
    s_gq.vtx[s_gq_v++] = n;
}

static void rg_list(const struct rg_cell *c)
{
    const uint32_t x0 = c->x & ~31u, y0 = c->y & ~15u, end = (c->width - 1u) | (y0 + RG_ROWS - 1u) << 10;
    const int dots = c->kind == RG_DOT || c->kind == RG_Z || c->kind == RG_CLEAR;
    const float z = c->kind == RG_TEST ? 16384.0f : 0.0f;
    gq_begin(c->psm, 3u, RG_COLS, 6u, 0u, 3u | 8u, 0u);     /* nearest, REPLACE with the texel's alpha */
    gq_w(0x9cu, RG_FB); gq_w(0x9du, c->width);
    gq_w(0x9eu, RG_ZB); gq_w(0x9fu, c->depth_width != 0u ? c->depth_width : RG_COLS);
    gq_w(0x15u, (uint32_t)c->x | (uint32_t)c->y << 10); gq_w(0x16u, end); gq_w(0xd5u, end);
    if (c->kind == RG_ADD) {
        gq_w(0x21u, 1u); gq_w(0xdfu, 0xaau); gq_w(0xe0u, 0xffffffu); gq_w(0xe1u, 0xffffffu);
    }
    if (c->kind == RG_Z || c->kind == RG_TEST) {
        gq_w(0x23u, 1u); gq_w(0xdeu, c->kind == RG_Z ? 1u : 7u); gq_w(0xe7u, c->kind == RG_Z ? 0u : 1u);
    }
    if (c->kind == RG_CLEAR) gq_w(0xd3u, 0x501u);
    if (dots) {
        gq_w(0x1eu, 0u);
        gq_w(0x12u, 0x0080011cu);
        for (uint32_t i = 0; i < RG_N; i++) {
            const uint32_t x = x0 + i % RG_COLS, y = y0 + i / RG_COLS;
            rg_dot(i + 1u, x, y);
            if (c->kind != RG_DOT) rg_dot(i + 1u, x + 1u, y + 1u);
        }
        const uint32_t at = GQ_PHYS(s_gq.vtx);
        gq_w(0x10u, at >> 8 & 0x000f0000u); gq_w(0x01u, at);
        gq_w(0x04u, c->kind == RG_DOT ? RG_N : 6u << 16 | 2u * RG_N);
    } else {
        const float w = (float)RG_COLS, h = (float)RG_ROWS, x = (float)x0, y = (float)y0;
        gq_vert(0.0f, 0.0f, 0xffffffffu, x, y, z);
        if (c->kind == RG_TRI) {
            gq_vert(w, 0.0f, 0xffffffffu, x + w, y, z);
            gq_vert(0.0f, h, 0xffffffffu, x, y + h, z);
        }
        gq_vert(w, h, 0xffffffffu, x + w, y + h, z);
        gq_prim(c->kind == RG_TRI ? 4u : 6u, 0u);
    }
    gq_w(0xd3u, 0u);
}

static void rg_forget(struct rg_look *l)
{
    memset(l, 0, sizeof(*l));
    for (uint32_t i = 0; i < RG_N; i++) s_rg_at[i] = RG_NOWHERE;
}

static void rg_note(struct rg_look *l, uint32_t n, uint32_t place)
{
    if (n == 0u || n > RG_N) {
        l->other++;
    } else if (s_rg_at[n - 1u] == RG_NOWHERE) {
        s_rg_at[n - 1u] = (int32_t)place;
        l->found++;
    } else if (l->twice++ == 0u) {
        l->twice_number = n;
        l->twice_place = place;
    }
}

/* The ways of the pixels found, in reading order, and the records of their map. */
static void rg_ways(const struct rg_cell *c, uint32_t width, struct rg_look *l)
{
    memset(s_rg_map, 0, sizeof(s_rg_map));
    for (uint32_t i = 0; i < RG_N; i++) {
        if (s_rg_at[i] == RG_NOWHERE) continue;
        const int32_t way = s_rg_at[i] - (int32_t)rg_place(c, width, i);
        uint32_t k = 0;
        while (k < l->ways && l->way[k] != way) k++;
        if (k == RG_WAYS) {
            l->more++;
            k--;
        } else if (k == l->ways) {
            l->way[l->ways++] = way;
        }
        s_rg_map[i / 8u] |= (k + 1u) << (4u * (i % 8u));
    }
}

static void rg_maps(const struct rg_cell *c, char part)
{
    static char row[32];
    for (uint32_t i = 0; i < RG_ROWS / 8u; i++) {
        snprintf(row, sizeof(row), "%s-%c%u", c->name, part, (unsigned int)i);
        hle_record(row, "PASS", i, &s_rg_map[64u * i], 64);
    }
}

/* One cell. Returns 0 when nothing more may be queued. */
static int rg_draw(const struct rg_cell *c)
{
    static char row[32];
    static struct rg_look look;
    const volatile uint32_t *const vram = (const volatile uint32_t *)(uintptr_t)GQ_VRAM(0u);
    const volatile uint16_t *const depth = rg_depth(c);
    uint32_t beside = 0, here = 0, there = 0;
    if (gq_late()) return 0;
    rg_before(c);
    rg_list(c);
    const int go_on = gq_submit(c->name);
    rg_forget(&look);
    for (uint32_t i = RG_SPLIT / 4u; i < RG_VRAM / 4u; i++) {
        const uint32_t p = vram[i], place = i - RG_FB / 4u;
        if (p == 0u) continue;
        if (c->psm != 3u) {
            if ((p & 0xffffu) != 0u) rg_note(&look, rg_number(c->psm, p & 0xffffu), 2u * place);
            if (p >> 16 != 0u) rg_note(&look, rg_number(c->psm, p >> 16), 2u * place + 1u);
            continue;
        }
        const uint32_t n = rg_number(3u, p);
        if (c->kind == RG_ADD) {
            if (n == 0u) continue;
            here += (p & 0x000f0f0fu) == rg_pattern(place);
            there += n <= RG_N && (p & 0x000f0f0fu) == rg_pattern(rg_place(c, c->width, n - 1u));
        }
        rg_note(&look, n, place);
    }
    const int depths = c->kind == RG_Z || c->kind == RG_CLEAR;
    for (uint32_t i = 0; !depths && i < RG_SPLIT / 2u; i++) {
        beside += depth[i] != (c->kind == RG_TEST ? (rg_hash(i - RG_ZB / 2u) & 1u) << 15 : 0u);
    }
    rg_ways(c, c->width, &look);
    uint32_t *const out = s_gq_row;
    memcpy(out, s_gq_out, 6u * sizeof(out[0]));
    out[6] = beside; out[7] = here; out[8] = there;
    memcpy(&out[9], &look, sizeof(look));
    hle_record(c->name, gq_status(), (uint32_t)c->x | (uint32_t)c->y << 16, out, 9u + RG_LOOK_WORDS);
    rg_maps(c, 'm');
    if (!depths) return go_on;
    rg_forget(&look);
    for (uint32_t i = 0; i < RG_SPLIT / 2u; i++) {
        if (depth[i] != 0u) rg_note(&look, depth[i], i - RG_ZB / 2u);
    }
    rg_ways(c, c->depth_width, &look);
    memcpy(out, &look, sizeof(look));
    snprintf(row, sizeof(row), "%s-z", c->name);
    hle_record(row, "PASS", c->depth_width, out, RG_LOOK_WORDS);
    rg_maps(c, 'z');
    return go_on;
}

static int rg_run(void)
{
    for (uint32_t i = 0; i < RG_N; i++) s_gq.tex[i] = rg_colour(i + 1u);
    for (uint32_t i = 0; i < RG_CELLS; i++) {
        if (!rg_draw(&rg_cells[i])) return 0;
    }
    return 1;
}
#endif /* GE_CASE_REGION */

#if PSP_ORACLE_CASE == GE_CASE_TALL
/* ---- Rows below the screen (PSP-GE-TALL-001, #6253, PLANNED) ----
 * PSP-GE-REGION-001 supplies the list setup, PSP-GE-DEPTHMAP-001 the CPU depth views. No scanout in either
 * display slot. Offsets from 0x04000000, ends excluded, all inside the 2 MiB saved before the first draw:
 *   0x004000..0x07c000   depth, at most 512 x 480 x 2. Both depth views permute bytes within 16 KiB blocks.
 *   0x07c000..0x0bbc00   small 5650 picture, 480 x 272 x 2.
 *   0x0c0000..0x1ec800   tall picture, at most 512 x 601 x 4. Its first 0x100000 bytes hold the 512x512 texture.
 * No draw crosses the VRAM end. The largest register value is a clip end, never a vertex.
 *
 * After the six list words, a checksum (xor each raw pixel into 2166136261, multiply by 16777619 each time)
 * and a map of rows with any colour, row 0 in bit 0. Clear adds the depth checksum, rows with any depth and
 * rows with a mismatch at y * zbw + x. GEQUAL and shrink have their own layouts below. PASS means the list
 * finished. The pixels are observations. */
#define TALL_Z 0x004000u
#define TALL_SMALL 0x07c000u
#define TALL_FB 0x0c0000u
#define TALL_ROWS 601u

static uint32_t s_tall_save[0x200000u / 4u];
static PspGeContext s_tall_context __attribute__((aligned(64)));

static int tall_idle(void)
{
    for (int slot = PSP_DISPLAY_SETBUF_IMMEDIATE; slot <= PSP_DISPLAY_SETBUF_NEXTFRAME; slot++) {
        void *top = NULL;
        int width, format;
        if (sceDisplayGetFrameBuf(&top, &width, &format, slot) < 0 || top != NULL) return 0;
    }
    return sceGeDrawSync(1) == PSP_GE_LIST_DONE;
}

static int tall_submit(const char *name)
{
    __asm__ volatile("sync" ::: "memory");
    if (gq_late() || s_hle_stop_requested || !tall_idle()) return 0;
    if (!gq_submit(name) || s_gq_pending || s_gq_out[4] == GQ_WAIT_REJECTED) {
        hle_record(name, s_gq_pending ? "TIMEOUT" : gq_status(), 0, s_gq_out, 6);
        return 0;
    }
    memset(s_gq_row, 0, sizeof(s_gq_row));
    memcpy(s_gq_row, s_gq_out, 6u * sizeof(uint32_t));
    return 1;
}

/* Through vertices use pixels. The transformed triangle has a 480-row viewport and ends just past 601 so row 600 covers a pixel centre. */
static void tall_shape(uint32_t prim, uint32_t width)
{
    const float w = (float)width;
    const uint32_t white = 0xffffffffu;
    if (prim == 3u) {
        gq_transform(0);
        gq_wf(0x42u, w / 2); gq_wf(0x43u, 240.0f);
        gq_w(0x4cu, (2048u - width / 2u) << 4); gq_w(0x4du, (2048u - 240u) << 4);
        gq_vert(0, 0, white, -1, -1, 0);
        gq_vert(0, 0, white, 1, -1, 0);
        gq_vert(0, 0, white, -1, 601.375f / 240.0f - 1, 0);
    } else if (prim == 0u) {
        for (uint32_t y = 0; y < TALL_ROWS; y++) gq_vert(0, 0, white, 16, (float)y, 0);
    } else {
        gq_vert(0, 0, white, prim == 1u ? 16 : 0, 0, 0);
        gq_vert(0, 0, white, prim == 1u ? 16 : w, TALL_ROWS, 0);
    }
    gq_prim(prim, 0);
}

/* Each half of each row has a distinct colour and depth, even after reducing the colour to 5650. */
static void tall_clear(uint32_t width)
{
    gq_w(0xd3u, 0x501u);
    for (uint32_t y = 0; y < 480u; y++) {
        for (uint32_t side = 0; side < 2u; side++) {
            const uint32_t col = gq_rgba(y << 3, y >> 5 << 2, side ? 240u : 80u, 255u);
            const float x = (float)(side * width / 2u), z = (float)(1u + y + side * 512u);
            gq_vert(0, 0, col, x, (float)y, z);
            gq_vert(0, 0, col, x + width / 2u, (float)y + 1, z);
        }
    }
    gq_prim(6u, 0);
    gq_w(0xd3u, 0u);
}

enum { TALL_CLEAR = 8, TALL_GEQUAL };

/* GEQUAL replaces the row map with a depth checksum then three samples per row, colour low and depth high.
 * At x = 0, 1, 2 the old depth is below, equal to and above the incoming 0x4000. */
static int tall_draw(const char *name, uint32_t psm, uint32_t width, uint32_t region, uint32_t scissor, uint32_t kind)
{
    if (gq_late() || !tall_idle()) return 0;
    const int clear = kind == TALL_CLEAR, test = kind == TALL_GEQUAL;
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(TALL_FB);
    volatile uint16_t *const z = (volatile uint16_t *)(uintptr_t)GQ_VRAM(TALL_Z + (psm ? 0x600000u : 0x200000u));
    const uint32_t rows = clear || test ? 480u : TALL_ROWS;
    for (uint32_t i = 0; i < width * rows / (psm ? 1u : 2u); i++) fb[i] = 0;
    if (clear || test) {
        for (uint32_t i = 0; i < width * rows; i++) z[i] = test ? (uint16_t)(0x3fffu + (i & 3u)) : 0;
    }
    gq_begin(psm, 3u, 64u, 6u, 0u, 11u, 0u);
    gq_w(0x1eu, 0);
    gq_w(0x9cu, TALL_FB); gq_w(0x9du, width);
    gq_w(0x9eu, TALL_Z); gq_w(0x9fu, width);
    gq_w(0x16u, (width - 1u) | region << 10); gq_w(0xd5u, (width - 1u) | scissor << 10);
    if (clear) {
        tall_clear(width);
    } else if (test) {
        gq_w(0x23u, 1u); gq_w(0xdeu, 7u); gq_w(0xe7u, 0u);
        gq_vert(0, 0, 0xffffffffu, 0, 0, 16384);
        gq_vert(0, 0, 0xffffffffu, (float)width, 480, 16384);
        gq_prim(6u, 0);
    } else {
        tall_shape(kind, width);
    }
    if (!tall_submit(name)) return 0;
    uint32_t *const out = s_gq_row;
    uint32_t colour = 2166136261u, depth = 2166136261u, sample = 8u;
    for (uint32_t y = 0; y < rows; y++) {
        uint32_t any = 0, any_z = 0, wrong = 0;
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t i = y * width + x;
            const uint32_t p = psm ? fb[i] : ((volatile uint16_t *)fb)[i];
            colour = (colour ^ p) * 16777619u;
            any |= p;
            if (!clear && !test) continue;
            const uint32_t d = z[i];
            depth = (depth ^ d) * 16777619u;
            any_z |= d;
            wrong |= d != 1u + y + (x < width / 2u ? 0u : 512u);
            if (test && x < 3u && ((y >= 270u && y <= 273u) || y >= 470u))
                out[sample++] = (p & 0xffffu) | d << 16;
        }
        const uint32_t bit = 1u << (y & 31u);
        if (!test && any) out[7u + y / 32u] |= bit;
        if (clear && any_z) out[27u + y / 32u] |= bit;
        if (clear && wrong) out[42u + y / 32u] |= bit;
    }
    out[6] = colour;
    if (clear) out[26] = depth;
    if (test) out[7] = depth;
    hle_record(name, "PASS", width, out, test ? sample : clear ? 57u : 26u);
    return 1;
}

/* Use the last clear as a 512x512 texture. Hash all 480x272 pixels and sample x = 120, 360 in 16 rows. */
static int tall_shrink(void)
{
    static const uint16_t rows[] = {0, 1, 32, 64, 96, 128, 152, 153, 154, 155, 192, 229, 230, 231, 270, 271};
    if (gq_late() || !tall_idle()) return 0;
    volatile uint16_t *const fb = (volatile uint16_t *)(uintptr_t)GQ_VRAM(TALL_SMALL);
    for (uint32_t i = 0; i < 480u * 272u; i++) fb[i] = 0;
    gq_begin(0u, 3u, 512u, 9u, 0u, 11u, 0u);
    gq_w(0x9cu, TALL_SMALL); gq_w(0x9du, 480u);
    gq_w(0x9eu, TALL_Z); gq_w(0x9fu, 480u);
    gq_w(0x16u, 479u | 271u << 10); gq_w(0xd5u, 479u | 271u << 10);
    gq_w(0xa0u, TALL_FB); gq_w(0xa8u, 0x040000u | 512u); gq_w(0xb8u, 0x0909u);
    gq_w(0xcbu, 0);
    gq_vert(0, 0, 0xffffffffu, 0, 0, 0);
    gq_vert(512, 480, 0xffffffffu, 480, 272, 0);
    gq_prim(6u, 0);
    if (!tall_submit("shrink")) return 0;
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < 480u * 272u; i++) hash = (hash ^ fb[i]) * 16777619u;
    s_gq_row[6] = hash;
    for (uint32_t i = 0; i < 32u; i++) s_gq_row[7u + i] = fb[480u * rows[i / 2u] + 120u + 240u * (i & 1u)];
    hle_record("shrink", "PASS", 0, s_gq_row, 39);
    return 1;
}

static int tall_cells(void)
{
    static const uint16_t ends[][2] = {
        {271, 271}, {272, 272}, {300, 300}, {479, 479}, {511, 511}, {1023, 1023}, {479, 271}, {271, 479},
    };
    static const struct { const char *name; uint32_t prim; } shapes[] = {
        {"sprite", 6}, {"tri", 3}, {"line", 1}, {"points", 0},
    };
    static char name[40];
    for (unsigned int psm = 0; psm <= 3; psm += 3) {
        for (unsigned int w = 480; w <= 512; w += 32) {
            const char *fmt = psm ? "8888" : "565";
            for (uint32_t k = 0; k < 4u; k++) {
                for (uint32_t i = 0; i < 8u; i++) {
                    const unsigned int r = ends[i][0], s = ends[i][1];
                    snprintf(name, sizeof(name), "%s-%u-%s-%u-%u", fmt, w, shapes[k].name, r, s);
                    if (!tall_draw(name, psm, w, r, s, shapes[k].prim)) return 0;
                }
            }
            snprintf(name, sizeof(name), "%s-%u-clear", fmt, w);
            if (!tall_draw(name, psm, w, 479, 479, TALL_CLEAR)) return 0;
            if (psm == 3 && w == 512 && !tall_shrink()) return 0;
            snprintf(name, sizeof(name), "%s-%u-gequal", fmt, w);
            if (!tall_draw(name, psm, w, 479, 479, TALL_GEQUAL)) return 0;
        }
    }
    return 1;
}

static int tall_run(void)
{
    hle_step("vram-save");
    if (!tall_idle() || sceGeEdramGetSize() != sizeof(s_tall_save) ||
        (uintptr_t)sceGeEdramGetAddr() != 0x04000000u || sceGeSaveContext(&s_tall_context) != 0) return 0;
    volatile uint32_t *const vram = (volatile uint32_t *)(uintptr_t)GQ_VRAM(0u);
    const uint32_t words = sizeof(s_tall_save) / 4u;
    sceKernelDcacheWritebackAll();
    for (uint32_t i = 0; i < words; i++) s_tall_save[i] = vram[i];
    const int ok = tall_cells();
    uint32_t restore[2] = {UINT32_MAX, UINT32_MAX};
    if (tall_idle()) {
        for (uint32_t i = 0; i < words; i++) vram[i] = s_tall_save[i];
        __asm__ volatile("sync" ::: "memory");
        restore[0] = 0;
        for (uint32_t i = 0; i < words; i++) restore[0] += vram[i] != s_tall_save[i];
        restore[1] = (uint32_t)sceGeRestoreContext(&s_tall_context);
    }
    s_gq_pending = restore[0] != 0 || restore[1] != 0;
    hle_record("vram-restore", s_gq_pending ? "FAIL" : "PASS", words, restore, 2);
    return ok && !s_gq_pending;
}
#endif /* GE_CASE_TALL */

#if PSP_ORACLE_CASE == GE_CASE_MIP_CHAINS
/* ---- Mip levels that do not halve (PSP-GE-MIP-003, #6074) ----
 * PSP-GE-MIP-001 has the level of detail and the choice of a level, for a 64x64 texture that halves and levels of one
 * colour. These cells ask which texel a level shows when the levels have any sizes, how two levels are mixed when each
 * is smoothed, and what picks TEXFILTER's shrinking or its enlarging filter.
 *
 * Every level is stored 64x64 with a buffer width of 64, whatever size the list gives it, so a read outside a level's
 * own size shows too. In the named texture the texel in column x and row y of level L is R = 32 L, G = 4 x, B = 4 y;
 * the noise texture has mc_noise of its number, for the rounding. A cell draws the 16x4 pixels x 16..31, y 8..11, with
 * REPLACE, over MC_BG, which no named texel has. Level of detail, bias and weight are in sixteenths.
 *
 *   ctl-<cell>             six cells of PSP-GE-MIP-001 with its flat levels. Five have one colour, which that run
 *                          measured: a window that differs is a FAIL. ctl-a-quad-w1to4 is for its digest there
 *   lv-<chain>-<t|q><n|s><f|d>-<L>   constant level L: t a through-mode sprite, q a 3D strip; n nearest, s smooth;
 *                          f the whole texture on 16x4 pixels, d a quarter of its width and a sixteenth of its height
 *   nz-<chain>-<t|q>-<L>   the smooth d cell with noise
 *   mx-<chain>-<t|q><n|s>-<L>-<w>    noise, levels L and L + 1 mixed by w
 *   fc-<filter>-...        the filter: TEXFILTER in hex, one field nearest and the other smooth, on `half`, repeated.
 *                          <t|q>-<r>: r texels a pixel, automatic level; b<r>-<bias>: the same with a bias, t only;
 *                          c<r>-<bias>: constant level; s<r>-<bias>: slope mode, slope 1/2, w = 1, q only; u<r>v<r>: two
 *                          rates; w<n>: a w that changes; m<r>-<bias>: TEXMODE's highest level 0; sq-, eight-<r>: on those chains
 *   au-<chain>-<t|q>-<r>   automatic level, two levels mixed, r level-0 texels a pixel
 *   ab-<chain>-<bias>      the same at two texels a pixel with a bias
 *   sl-<chain>-<w>-<bias>  slope mode, slope 1, clip w
 *   ov-<chain>-<bias>      constant levels far outside the chain
 *   wr-<chain>-<L>         constant level, repeated, from half a texture before its start to half a one after its end
 *
 * A record is the 64 raw pixels, row by row; its result is how the wait ended << 28 | sceGeDrawSync(1) << 24 | the
 * microseconds of the list. PASS means that the list ran. `vram-restore`: words that are not back, pixels changed
 * outside the window. VRAM 0x100000 to 0x103fff is written, saved before and put back after. */
#define MC_BG 0x00ffffffu
#define MC_SAVE_WORDS 4096u         /* rows 0 to 15 of the 256-wide picture */
#define MC_X 16u
#define MC_Y 8u
#define MC_W 16u
#define MC_H 4u
#define MC_LEVEL_WORDS 4096u        /* 64 x 64 texels */
#define MC_CHAINS 8u

enum { MC_NAMES, MC_NOISE };
enum { MC_AUTO, MC_CONST, MC_SLOPE };

/* A level's size as log2(height) << 4 | log2(width), as TSIZE has it with eight bits for each. */
static const struct mc_chain { const char *name; uint8_t levels, size[8]; } mc_chains[MC_CHAINS] = {
    {"half", 8, {0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x00, 0x00}},
    {"sq", 5, {0x66, 0x66, 0x55, 0x55, 0x44}},
    {"grow", 3, {0x66, 0x44, 0x66}},
    {"eight", 8, {0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33}},
    {"turn", 2, {0x65, 0x46}},
    {"one", 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {"long", 8, {0x44, 0x33, 0x22, 0x11, 0x00, 0x00, 0x00, 0x00}},
    {"wide", 4, {0x56, 0x55, 0x54, 0x53}},
};
enum { MC_HALF, MC_SQ, MC_EIGHT = 3, MC_TURN, MC_ONE };

struct mc_cell {
    uint8_t chain, pattern, quad, mode, max, repeat;
    int bias;
    uint32_t filter;
    float slope, u0, v0, u1, v1, w0, w1;    /* texels of level 0; clip w at the left and right edge */
};

static uint32_t s_mc_save[MC_SAVE_WORDS];
static char s_mc_name[40];
static int s_mc_controls_ok = 1;

static uint32_t mc_noise(uint32_t i)
{
    uint32_t x = i * 0x9e3779b9u + 0x165667b1u;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    x *= 0x297a2d39u;
    return (x ^ (x >> 15)) | 0xff000000u;
}

/* PSP-GE-MIP-001's colour of a level. */
static uint32_t mc_flat(uint32_t level)
{
    return gq_rgba(level * 32u, level & 1u ? 0u : 255u, 0x80u, 255u);
}

static void mc_textures(int flat)
{
    for (uint32_t i = 0; i < 8u * MC_LEVEL_WORDS; i++) {
        const uint32_t level = i / MC_LEVEL_WORDS, x = i & 63u, y = i >> 6 & 63u;
        s_gq.tex[MC_NAMES * 8u * MC_LEVEL_WORDS + i] = flat ? mc_flat(level) : gq_rgba(32u * level, 4u * x, 4u * y, 255u);
        s_gq.tex[MC_NOISE * 8u * MC_LEVEL_WORDS + i] = mc_noise(i);
    }
}

static void mc_list(const struct mc_cell *c)
{
    const struct mc_chain *const chain = &mc_chains[c->chain];
    const uint32_t white = 0xffffffffu;
    gq_begin(3u, 3u, 64u, 6u, c->filter, 3u | 8u, 0u);
    for (uint32_t l = 0; l < 8u; l++) {     /* a level past the chain's last: as the last, and never picked */
        const uint32_t size = chain->size[l < chain->levels ? l : chain->levels - 1u];
        const uint32_t at = GQ_PHYS(&s_gq.tex[(c->pattern * 8u + l) * MC_LEVEL_WORDS]);
        gq_w(0xa0u + l, at); gq_w(0xa8u + l, (at >> 8 & 0x000f0000u) | 64u);
        gq_w(0xb8u + l, (size >> 4) << 8 | (size & 15u));
    }
    gq_w(0xc2u, (uint32_t)c->max << 16); gq_w(0xc7u, c->repeat ? 0u : 0x101u);
    gq_w(0xc8u, ((uint32_t)c->bias & 255u) << 16 | c->mode); gq_wf(0xd0u, c->slope);
    gq_w(0xcbu, 0);
    if (!c->quad) {
        gq_vert(c->u0, c->v0, white, MC_X, MC_Y, 0);
        gq_vert(c->u1, c->v1, white, MC_X + MC_W, MC_Y + MC_H, 0);
        gq_prim(6u, 0);
        return;
    }
    const float w = (float)(1u << (chain->size[0] & 15u)), h = (float)(1u << (chain->size[0] >> 4));
    const float xl = ((float)MC_X - 128.0f) / 128.0f, xr = ((float)(MC_X + MC_W) - 128.0f) / 128.0f;
    const float yt = ((float)MC_Y - 128.0f) / 128.0f, yb = ((float)(MC_Y + MC_H) - 128.0f) / 128.0f;
    gq_transform(1);
    gq_vert(c->u0 / w, c->v0 / h, white, xl * c->w0, yt * c->w0, c->w0);
    gq_vert(c->u1 / w, c->v0 / h, white, xr * c->w1, yt * c->w1, c->w1);
    gq_vert(c->u0 / w, c->v1 / h, white, xl * c->w0, yb * c->w0, c->w0);
    gq_vert(c->u1 / w, c->v1 / h, white, xr * c->w1, yb * c->w1, c->w1);
    gq_prim(4u, 0);
}

/* Draws the cell s_mc_name and writes its record. `want`: a control's colour, NULL for none. 0: nothing more may
 * be queued. */
static int mc_draw(const struct mc_cell *c, const uint32_t *want)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    if (gq_late() || s_hle_stop_requested || sceGeDrawSync(1) != PSP_GE_LIST_DONE) return 0;
    for (uint32_t i = 0; i < MC_W * MC_H; i++) fb[(MC_Y + i / MC_W) * GQ_STRIDE + MC_X + i % MC_W] = MC_BG;
    __asm__ volatile("sync" ::: "memory");
    mc_list(c);
    const int ran = gq_submit(s_mc_name) && !s_gq_pending && s_gq_out[4] != GQ_WAIT_REJECTED;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < MC_W * MC_H; i++) {
        s_gq_row[i] = fb[(MC_Y + i / MC_W) * GQ_STRIDE + MC_X + i % MC_W];
        wrong += want != NULL && s_gq_row[i] != *want;
    }
    if (wrong != 0u) s_mc_controls_ok = 0;
    const uint32_t us = s_gq_out[3] < 0x00ffffffu ? s_gq_out[3] : 0x00ffffffu;
    hle_record(s_mc_name, wrong != 0u ? "FAIL" : gq_status(), s_gq_out[4] << 28 | (s_gq_out[2] & 15u) << 24 | us,
               s_gq_row, MC_W * MC_H);
    return ran;
}

static struct mc_cell mc_base(uint32_t chain, uint32_t pattern, uint32_t quad, uint32_t mode, int bias, uint32_t filter)
{
    const struct mc_cell c = {
        .chain = (uint8_t)chain, .pattern = (uint8_t)pattern, .quad = (uint8_t)quad, .mode = (uint8_t)mode,
        .max = (uint8_t)(mc_chains[chain].levels - 1u), .bias = bias, .filter = filter,
        .slope = 1.0f, .w0 = 1.0f, .w1 = 1.0f,
    };
    return c;
}

/* The whole texture, or its part `d`, a little beside the texels' edges so that no pixel falls on one. */
static void mc_part(struct mc_cell *c, int detail)
{
    const uint32_t size = mc_chains[c->chain].size[0];
    const float w = (float)(1u << (size & 15u)), h = (float)(1u << (size >> 4));
    c->u0 = detail ? w * 81.0f / 256.0f : w * 3.0f / 512.0f;
    c->v0 = detail ? h * 37.0f / 256.0f : h * 5.0f / 512.0f;
    c->u1 = c->u0 + (detail ? w / 4.0f : w);
    c->v1 = c->v0 + (detail ? h / 16.0f : h);
}

/* ru and rv sixteenths of a level-0 texel a pixel, repeated, from a place where nearest and smooth differ. */
static void mc_rate(struct mc_cell *c, uint32_t ru, uint32_t rv)
{
    c->repeat = 1;
    c->u0 = 20.25f; c->v0 = 9.25f;
    c->u1 = c->u0 + (float)ru; c->v1 = c->v0 + (float)rv / 4.0f;
}

static char mc_sign(int bias)
{
    return bias < 0 ? 'm' : 'p';
}

static unsigned int mc_size(int bias)
{
    return (unsigned int)(bias < 0 ? -bias : bias);
}

#define MC_NAME(...) snprintf(s_mc_name, sizeof(s_mc_name), __VA_ARGS__)
#define MC_COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int mc_run_controls(void)
{
    /* level, weight: what PSP-GE-MIP-001 measured; 255: it has no single colour */
    static const struct { const char *name; uint8_t quad, mode; int8_t bias; uint8_t filter, u, v, w0, w1, level, weight; } ctl[] = {
        {"c-b3", 0, MC_CONST, 48, 4, 16, 4, 1, 1, 3, 0}, {"cl-b0f4", 0, MC_CONST, 4, 6, 16, 4, 1, 1, 0, 4},
        {"al-1x5", 0, MC_AUTO, 0, 6, 24, 6, 1, 1, 0, 8}, {"al-6x", 0, MC_AUTO, 0, 6, 96, 24, 1, 1, 2, 8},
        {"s-s1-w3", 1, MC_SLOPE, 0, 6, 16, 4, 3, 3, 2, 11}, {"a-quad-w1to4", 1, MC_AUTO, 0, 6, 32, 8, 1, 4, 255, 0},
    };
    mc_textures(1);
    for (uint32_t i = 0; i < MC_COUNT(ctl); i++) {
        struct mc_cell c = mc_base(MC_HALF, MC_NAMES, ctl[i].quad, ctl[i].mode, ctl[i].bias, ctl[i].filter);
        uint32_t want = 0;
        c.u1 = ctl[i].u; c.v1 = ctl[i].v; c.w0 = ctl[i].w0; c.w1 = ctl[i].w1;
        for (uint32_t k = 0; k < 24u && ctl[i].level != 255u; k += 8u) {
            const uint32_t a = mc_flat(ctl[i].level) >> k & 255u, b = mc_flat(ctl[i].level + 1u) >> k & 255u;
            want |= (a * (16u - ctl[i].weight) + b * ctl[i].weight) >> 4 << k;
        }
        MC_NAME("ctl-%s", ctl[i].name);
        if (!mc_draw(&c, ctl[i].level != 255u ? &want : NULL)) return 0;
    }
    mc_textures(0);
    return 1;
}

static int mc_run_levels(void)
{
    for (uint32_t n = 0; n < MC_CHAINS; n++) {
        for (uint32_t k = 0; k < 8u; k++) {
            for (uint32_t l = 0; l < mc_chains[n].levels; l++) {
                struct mc_cell c = mc_base(n, MC_NAMES, k >> 2, MC_CONST, (int)l * 16, k & 2u ? 0x105u : 0x004u);
                mc_part(&c, k & 1u);
                MC_NAME("lv-%s-%c%c%c-%u", mc_chains[n].name, k & 4u ? 'q' : 't', k & 2u ? 's' : 'n', k & 1u ? 'd' : 'f',
                        (unsigned int)l);
                if (!mc_draw(&c, NULL)) return 0;
            }
        }
        for (uint32_t k = 0; k < 2u; k++) {
            for (uint32_t l = 0; l < mc_chains[n].levels; l++) {
                struct mc_cell c = mc_base(n, MC_NOISE, k, MC_CONST, (int)l * 16, 0x105u);
                mc_part(&c, 1);
                MC_NAME("nz-%s-%c-%u", mc_chains[n].name, k ? 'q' : 't', (unsigned int)l);
                if (!mc_draw(&c, NULL)) return 0;
            }
        }
    }
    return 1;
}

static int mc_run_mix(void)
{
    static const uint8_t weight[] = {1, 5, 8, 11, 15};
    for (uint32_t n = 0; n < MC_CHAINS; n++) {
        for (uint32_t k = 0; k < 4u && n != MC_ONE; k++) {
            for (uint32_t l = 0; l < 2u && l + 1u < mc_chains[n].levels; l++) {
                for (uint32_t i = 0; i < MC_COUNT(weight); i++) {
                    struct mc_cell c = mc_base(n, MC_NOISE, k >> 1, MC_CONST, (int)(16u * l + weight[i]), k & 1u ? 0x107u : 0x006u);
                    mc_part(&c, 1);
                    MC_NAME("mx-%s-%c%c-%u-%u", mc_chains[n].name, k & 2u ? 'q' : 't', k & 1u ? 's' : 'n', (unsigned int)l, weight[i]);
                    if (!mc_draw(&c, NULL)) return 0;
                }
            }
        }
    }
    return 1;
}

static int mc_run_filter(uint32_t filter)
{
    static const uint8_t rate[] = {8, 12, 14, 15, 16, 17, 18, 20, 22, 23, 24, 25, 28, 32, 48, 64};
    static const uint8_t rates[][2] = {{32, 8}, {8, 32}, {16, 32}, {32, 16}};
    static const float ends[][2] = {{1, 4}, {4, 1}, {0.5f, 2}};
    static const struct { char kind; uint8_t rate; int8_t bias; } biased[] = {
        {'b', 16, -16}, {'b', 16, -8}, {'b', 16, -1}, {'b', 16, 1}, {'b', 16, 7}, {'b', 16, 8}, {'b', 16, 9}, {'b', 16, 16},
        {'b', 32, -32}, {'b', 32, -17}, {'b', 32, -16}, {'b', 32, -15}, {'b', 32, -9}, {'b', 32, -8}, {'b', 32, -7},
        {'b', 8, 8}, {'b', 8, 15}, {'b', 8, 16}, {'b', 8, 17}, {'b', 8, 24}, {'b', 8, 25}, {'b', 8, 32},
        {'c', 8, -16}, {'c', 8, -1}, {'c', 8, 0}, {'c', 8, 1}, {'c', 8, 7}, {'c', 8, 8}, {'c', 8, 9}, {'c', 8, 16}, {'c', 8, 24},
        {'c', 16, -16}, {'c', 16, -1}, {'c', 16, 0}, {'c', 16, 1}, {'c', 16, 7}, {'c', 16, 8}, {'c', 16, 9}, {'c', 16, 16}, {'c', 16, 24},
        {'c', 32, -16}, {'c', 32, -1}, {'c', 32, 0}, {'c', 32, 1}, {'c', 32, 7}, {'c', 32, 8}, {'c', 32, 9}, {'c', 32, 16}, {'c', 32, 24},
        {'s', 8, -1}, {'s', 8, 0}, {'s', 8, 1}, {'s', 8, 8}, {'s', 8, 16},
        {'s', 32, -1}, {'s', 32, 0}, {'s', 32, 1}, {'s', 32, 8}, {'s', 32, 16},
        {'m', 8, 0}, {'m', 8, 32}, {'m', 32, -32}, {'m', 32, 0}, {'m', 32, 16},
    };
    const unsigned int f = (unsigned int)filter;
    for (uint32_t i = 0; i < 2u * MC_COUNT(rate); i++) {
        const uint32_t quad = i / MC_COUNT(rate), r = rate[i % MC_COUNT(rate)];
        struct mc_cell c = mc_base(MC_HALF, MC_NAMES, quad, MC_AUTO, 0, filter);
        mc_rate(&c, r, r);
        MC_NAME("fc-%03x-%c-%u", f, quad ? 'q' : 't', (unsigned int)r);
        if (!mc_draw(&c, NULL)) return 0;
    }
    for (uint32_t i = 0; i < MC_COUNT(biased); i++) {
        const char kind = biased[i].kind;
        struct mc_cell c = mc_base(MC_HALF, MC_NAMES, kind == 's', kind == 'c' ? MC_CONST : kind == 's' ? MC_SLOPE : MC_AUTO,
                                   biased[i].bias, filter);
        mc_rate(&c, biased[i].rate, biased[i].rate);
        c.slope = 0.5f;
        if (kind == 'm') c.max = 0;
        MC_NAME("fc-%03x-%c%u-%c%u", f, kind, biased[i].rate, mc_sign(biased[i].bias), mc_size(biased[i].bias));
        if (!mc_draw(&c, NULL)) return 0;
    }
    for (uint32_t i = 0; i < MC_COUNT(rates); i++) {
        struct mc_cell c = mc_base(MC_HALF, MC_NAMES, 0, MC_AUTO, 0, filter);
        mc_rate(&c, rates[i][0], rates[i][1]);
        MC_NAME("fc-%03x-u%uv%u", f, rates[i][0], rates[i][1]);
        if (!mc_draw(&c, NULL)) return 0;
    }
    for (uint32_t i = 0; i < MC_COUNT(ends); i++) {
        struct mc_cell c = mc_base(MC_HALF, MC_NAMES, 1, MC_AUTO, 0, filter);
        mc_rate(&c, 16, 16);
        c.w0 = ends[i][0]; c.w1 = ends[i][1];
        MC_NAME("fc-%03x-w%u", f, (unsigned int)i);
        if (!mc_draw(&c, NULL)) return 0;
    }
    for (uint32_t i = 0; i < 12u; i++) {
        static const uint8_t few[6] = {8, 16, 17, 24, 25, 32};
        const uint32_t chain = i < 6u ? MC_SQ : MC_EIGHT;
        struct mc_cell c = mc_base(chain, MC_NAMES, 0, MC_AUTO, 0, filter);
        mc_rate(&c, few[i % 6u], few[i % 6u]);
        MC_NAME("fc-%03x-%s-%u", f, mc_chains[chain].name, few[i % 6u]);
        if (!mc_draw(&c, NULL)) return 0;
    }
    return 1;
}

static int mc_run_detail(void)
{
    static const uint8_t rate[] = {8, 16, 24, 32, 48, 64, 96, 128};
    static const int8_t bias[] = {-8, 8, 16};
    for (uint32_t n = 0; n < MC_CHAINS; n++) {
        for (uint32_t i = 0; i < 2u * MC_COUNT(rate); i++) {
            const uint32_t quad = i / MC_COUNT(rate), r = rate[i % MC_COUNT(rate)];
            struct mc_cell c = mc_base(n, MC_NAMES, quad, MC_AUTO, 0, 0x006u);
            mc_rate(&c, r, r);
            MC_NAME("au-%s-%c-%u", mc_chains[n].name, quad ? 'q' : 't', (unsigned int)r);
            if (!mc_draw(&c, NULL)) return 0;
        }
        for (uint32_t i = 0; i < MC_COUNT(bias); i++) {
            struct mc_cell c = mc_base(n, MC_NAMES, 0, MC_AUTO, bias[i], 0x006u);
            mc_rate(&c, 32, 32);
            MC_NAME("ab-%s-%c%u", mc_chains[n].name, mc_sign(bias[i]), mc_size(bias[i]));
            if (!mc_draw(&c, NULL)) return 0;
        }
        for (uint32_t i = 0; i < 4u; i++) {
            const uint32_t w = i & 2u ? 3u : 1u, b = i & 1u ? 8u : 0u;
            struct mc_cell c = mc_base(n, MC_NAMES, 1, MC_SLOPE, (int)b, 0x006u);
            mc_rate(&c, 16, 16);
            c.w0 = c.w1 = (float)w;
            MC_NAME("sl-%s-%u-p%u", mc_chains[n].name, (unsigned int)w, (unsigned int)b);
            if (!mc_draw(&c, NULL)) return 0;
        }
        for (uint32_t i = 0; i < 2u; i++) {
            const int b = i ? 127 : -128;
            struct mc_cell c = mc_base(n, MC_NAMES, 0, MC_CONST, b, 0x006u);
            mc_part(&c, 0);
            MC_NAME("ov-%s-%c%u", mc_chains[n].name, mc_sign(b), mc_size(b));
            if (!mc_draw(&c, NULL)) return 0;
        }
        for (uint32_t l = 0; l < mc_chains[n].levels; l++) {
            struct mc_cell c = mc_base(n, MC_NAMES, 0, MC_CONST, (int)l * 16, 0x004u);
            mc_part(&c, 0);
            const float w = c.u1 - c.u0, h = c.v1 - c.v0;
            c.repeat = 1;
            c.u0 -= w / 2.0f; c.u1 += w / 2.0f; c.v0 -= h / 2.0f; c.v1 += h / 2.0f;
            MC_NAME("wr-%s-%u", mc_chains[n].name, (unsigned int)l);
            if (!mc_draw(&c, NULL)) return 0;
        }
    }
    return 1;
}

static int mc_cells(void)
{
    static const uint16_t filter[] = {0x005, 0x104, 0x007, 0x106, 0x001, 0x100};
    if (!mc_run_controls() || !mc_run_levels() || !mc_run_mix()) return 0;
    for (uint32_t i = 0; i < MC_COUNT(filter); i++) {
        if (!mc_run_filter(filter[i])) return 0;
    }
    return mc_run_detail();
}

static int mc_run(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    hle_step("vram-save");
    if (sceGeDrawSync(1) != PSP_GE_LIST_DONE) return 0;
    for (uint32_t i = 0; i < MC_SAVE_WORDS; i++) s_mc_save[i] = fb[i];
    for (uint32_t i = 0; i < MC_SAVE_WORDS; i++) fb[i] = MC_BG;
    const int go_on = mc_cells();
    uint32_t back[2] = {UINT32_MAX, UINT32_MAX};
    if (s_gq_pending || sceGeDrawSync(1) != PSP_GE_LIST_DONE) {
        hle_need_restart(HLE_STEP_LINE("restart-needed"));      /* the GE may still draw: nothing is touched */
    } else {
        back[0] = back[1] = 0;
        for (uint32_t i = 0; i < MC_SAVE_WORDS; i++) {
            const uint32_t x = i % GQ_STRIDE, y = i / GQ_STRIDE;
            const int inside = x >= MC_X && x < MC_X + MC_W && y >= MC_Y && y < MC_Y + MC_H;
            back[1] += !inside && fb[i] != MC_BG;
            fb[i] = s_mc_save[i];
        }
        __asm__ volatile("sync" ::: "memory");
        for (uint32_t i = 0; i < MC_SAVE_WORDS; i++) back[0] += fb[i] != s_mc_save[i];
    }
    hle_record("vram-restore", back[0] == 0u ? "PASS" : "FAIL", (uint32_t)s_mc_controls_ok, back, 2);
    return go_on;
}
#endif /* GE_CASE_MIP_CHAINS */

#if PSP_ORACLE_CASE == GE_CASE_RAM_TARGET
/* ---- A picture in main memory (PSP-GE-RAMTARGET-001, #3286) ----
 * Where do the pixels go when FRAMEBUFPTR and FRAMEBUFWIDTH name an address in main memory: there, into VRAM at the low bits
 * of the address, or somewhere else? The same for the depth buffer.
 *
 * The program owns the same 96 KiB in six 2 MiB stretches of main memory, at 0x08800000, 0x09000000, 0x09200000,
 * 0x09400000, 0x09600000 and 0x09800000 plus one offset, and saves all of VRAM. So if the GE dropped bit 23 or 24 of an
 * address at 0x098xxxxx, or took only its low 21 bits, the pixels would still land in memory that is this program's or is saved. A
 * picture has 64 KiB, with a guard of 16 KiB before and after it. Every word of a block, and of VRAM, holds its own
 * background: 0x11111111 times 2 for VRAM, times 3 to 8 for the blocks in the order above. A pixel that a blend or a
 * kept alpha made from the background therefore names the memory it was read from. The plain picture in VRAM is at the
 * blocks' offset ^ 0x100000.
 *
 * Targets: vram, and m088, m090, m092, m094, m096, m098. Formats: 565, 5551, 4444, 8888. Cells, in this order:
 *   <target>-<format>-<clear|flat|tex|blend>   16x4 pixels in clear mode, one colour, numbered texels, half of a colour
 *                            over half of what is there. vram is the control: FAIL if the words aren't where they belong
 *   copy-<target>            a block transfer of 16x4 pixels of 32 bits to the same place: the control for the blocks
 *   m098-first               one row of 16 pixels in clear mode, before any other drawing into main memory
 *   big-<target>-<format>    the whole 64 KiB, 512 (565) or 256 (8888) pixels a row, from a repeated texture
 *   see-<draw|copy>-<target>-<format>   when the CPU sees it; a second record `-cpu`, below
 *   read-<target>-<format>-<how>   16x2 pixels drawn there, then used as a texture for a picture in VRAM: in one list with
 *                            TEXSYNC and TEXFLUSH (one), in one list without them (bare), in the next list (two)
 *   z-<vram|m098>-<format>-<op>   the picture in VRAM, depth there or in main memory. write: z 0x1234; clear: depth alone,
 *                            0x5678, in clear mode; test: write, then GEQUAL with 0x1200 on the left and 0x1300 on the right half;
 *                            read: GEQUAL without a write, z 0x800, 0x1800 ... 0xe800 and 0xffff from left to right
 *   hi-<byte>-<format>       m098's low 24 bits with another high byte. Last, because 0x04 and 0x00 name a place behind VRAM: if
 *                            the pixels are nowhere, no other answer is lost
 *
 * After each list the CPU looks at every word of VRAM and of the blocks, uncached. `<cell>`: the six list words; the number
 * of changed words in VRAM and in the six blocks; changed words outside the pictures; runs of changed words; a
 * checksum (xor each into 2166136261, times 16777619); the last one's address; then address and length in words of the first
 * eight runs. The result is the number of changed words. `<cell>-px`: the first 64 of them, in the order of their addresses.
 * `see-...-cpu`, t in microseconds from the enqueue, 0xffffffff for never: the list's end; the GE's rest; the first and the last
 * word changed at the target, and in VRAM at the target's low 21 bits; then those four words read cached after the GE's rest,
 * read uncached, and read cached after an invalidate; then a word that the CPU read before and then changed uncached, read
 * cached: 1 means that the cache still held the old one, so a cached line outlives the calls around a list; the last is the
 * background the four began with, target and VRAM. `see-...-times`: how often it was measured (9 when nothing stopped it); how many of
 * the repeats had other changed words, another checksum or other words from the cache than the first; then least, middle and most
 * of the six times.
 *
 * `must-fail`: calls that must be refused, or the program doesn't reach the PSP's own functions: sceGeListSync of the list -1,
 * sceGeDrawSync in mode 2, and a second block at m088's address. Then the SDK version the program declares; it calls nothing to
 * declare one.
 *
 * Between two boots these words may differ, and no others: in `<cell>` 0 (the list's number), 3 (microseconds) and, together, 1
 * and 4 (state 0 and wait 0, or 0x80000100 and 1: the finished list was already gone when it was asked about); in `-cpu` 0 to 5 and
 * in `-times` 2 to 19 (microseconds); in `layout` 8 and 9 (addresses of the copy and the texture). Word 7 of `layout`, the offset,
 * is the first free one: if it differs, every address in the records moves with it. A `read-...-bare` cell that differs is an answer:
 * without TEXSYNC the order isn't fixed.
 *
 * Nothing more is drawn after a changed word outside the pictures, a control that fails, a list that the GE refuses, a list that
 * doesn't end, or a list that changed nothing anywhere. After the last two the pixels may have gone to memory that isn't ours: the
 * program asks for a restart and refuses to unload, also when sceGeBreak made the GE idle again. `skipped` says why it stopped:
 * 0xfffffff1 nowhere, f2 outside, f3 control, f4 no memory, f5 a list that doesn't end, f6 refused; 0xfffffffe the time is up;
 * 0xffffffff the program was asked to stop. At the end VRAM is put back and the blocks are freed.
 *
 * A list that doesn't end has the status TIMEOUT. If the GE is idle after the break, the record counts what the list had changed by
 * then. If the GE stays busy nothing is counted, and VRAM isn't put back: the result and words 6 to 33 are 0xffffffff, and there is
 * no `-px`. The repeats of a `see` cell have no records, but one that stops the program has: `<cell>-again`, and its `-px`. */
#ifndef RT_AT                        /* a host check maps them elsewhere */
#define RT_AT(a) ((volatile uint32_t *)(uintptr_t)((a) | 0x40000000u))
#define RT_CACHED(a) ((volatile uint32_t *)(uintptr_t)(a))
#endif
#define RT_VRAM 0x04000000u
#define RT_VRAM_BYTES 0x00200000u
#define RT_BLOCK 0x18000u
#define RT_GUARD 0x4000u
#define RT_PICTURE 0x10000u
#define RT_REGIONS 7u
#define RT_M098 6u
#define RT_WORDS 34u
#define RT_RUNS 8u
#define RT_CLEAR_MODE 0x301u
#define RT_BUSY_US 5000u
#define RT_REPEATS 9u                 /* measurements of each time */

enum { RT_CLEAR, RT_FLAT, RT_TEX, RT_BLEND, RT_OPS };
enum { RT_NOWHERE = 1, RT_OUTSIDE, RT_CONTROL, RT_MEMORY, RT_HANG, RT_REFUSED };

static const char *const rt_target_name[RT_REGIONS] = {"vram", "m088", "m090", "m092", "m094", "m096", "m098"};
static const uint32_t rt_space[RT_REGIONS] = {
    RT_VRAM, 0x08800000u, 0x09000000u, 0x09200000u, 0x09400000u, 0x09600000u, 0x09800000u,
};
static const char *const rt_format[4] = {"565", "5551", "4444", "8888"};
static SceUID s_rt_uid[RT_REGIONS];       /* [0]: the copy of VRAM */
static uint32_t *s_rt_save;
static uint32_t s_rt_off;                 /* of the blocks in their 2 MiB */
static uint32_t s_rt_why;
static int s_rt_quiet;                    /* a repeat: no records */
static uint32_t s_rt_sum[2];              /* changed words and checksum of the last list */
static char s_rt_name[40];
static struct {
    uint32_t on, at[4], old[4], out[21];
} s_rt_see;
static volatile uint32_t s_rt_line[16] __attribute__((aligned(64)));

#define RT_NAME(...) snprintf(s_rt_name, sizeof(s_rt_name), __VA_ARGS__)

static uint32_t rt_bg(uint32_t region)
{
    return 0x11111111u * (region + 2u);
}

static uint32_t rt_base(uint32_t region)
{
    return rt_space[region] + (region ? s_rt_off : 0u);
}

static uint32_t rt_size(uint32_t region)
{
    return region ? RT_BLOCK : RT_VRAM_BYTES;
}

/* The picture of a target; VRAM's own isn't at the low bits of the others. */
static uint32_t rt_picture(uint32_t region)
{
    return rt_space[region] + (region ? s_rt_off : s_rt_off ^ 0x100000u) + RT_GUARD;
}

static uint32_t rt_low(uint32_t address)
{
    return RT_VRAM | (address & (RT_VRAM_BYTES - 1u));
}

static int rt_idle(void)
{
    return !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
}

/* Just before the enqueue: put the watched words into the data cache. */
static void rt_warm(void)
{
    if (!s_rt_see.on) return;
    volatile uint32_t *const line = RT_CACHED(GQ_PHYS(s_rt_line));
    for (uint32_t i = 0; i < 4u; i++) s_rt_see.old[i] = *RT_CACHED(s_rt_see.at[i]);
    (void)*line;
    *RT_AT(GQ_PHYS(s_rt_line)) = 1u;
}

/* Right after it: when does each word change, and when is the GE done? Uncached, for at most RT_BUSY_US. */
static void rt_watch(int qid, uint32_t t0)
{
    if (!s_rt_see.on || qid < 0) return;
    uint32_t *const t = s_rt_see.out;       /* rt_see has marked them as never */
    for (;;) {
        const uint32_t now = sceKernelGetSystemTimeLow() - t0;
        uint32_t open = 0;
        for (uint32_t i = 0; i < 4u; i++) {
            if (t[2u + i] == UINT32_MAX && *RT_AT(s_rt_see.at[i]) != s_rt_see.old[i]) t[2u + i] = now;
        }
        if (t[0] == UINT32_MAX) {
            const int state = sceGeListSync(qid, 1);
            if (state == PSP_GE_LIST_DONE || (uint32_t)state == 0x80000100u) t[0] = now;
            else open = 1;
        }
        if (t[1] == UINT32_MAX) {
            if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) t[1] = now;
            else open = 1;
        }
        if (now > RT_BUSY_US || (!open && now > t[1] + 200u)) return;
    }
}

/* The record of what the list changed, and the backgrounds back. `control`: the words it has to change at
 * `want`, 0 for no control. Returns 0 when nothing more may be drawn. */
static int rt_finish(int ran, uint32_t want, uint32_t control)
{
    static uint32_t out[RT_WORDS];
    static char name[56];
    uint32_t *const px = s_gq_row;
    const int idle = rt_idle(), hang = s_gq_out[4] == GQ_WAIT_DEADLINE || !idle;
    uint32_t total = 0, stray = 0, runs = 0, sum = 2166136261u, last = 0;
    memset(out, 0, sizeof(out));
    memset(s_gq_row, 0, sizeof(s_gq_row));
    memcpy(out, s_gq_out, 6u * sizeof(uint32_t));
    if (!idle) {                            /* it may still draw: nothing is counted or touched */
        s_rt_why = RT_HANG;
        memset(out + 6, 0xff, (RT_WORDS - 6u) * sizeof(uint32_t));
        snprintf(name, sizeof(name), "%s%s", s_rt_name, s_rt_quiet ? "-again" : "");
        hle_record(name, "TIMEOUT", UINT32_MAX, out, RT_WORDS);
        return 0;
    }
    for (uint32_t r = 0; r < RT_REGIONS; r++) {
        const uint32_t base = rt_base(r), words = rt_size(r) / 4u, bg = rt_bg(r);
        volatile uint32_t *const p = RT_AT(base);
        for (uint32_t i = 0; i < words; i++) {
            const uint32_t v = p[i];
            if (v == bg) continue;
            const uint32_t at = base + i * 4u, in_block = (at & 0xfffffu) - (s_rt_off & 0xfffffu);
            p[i] = bg;
            if (total < 64u) px[total] = v;
            if (last == 0u || at != last + 4u) {
                if (runs < RT_RUNS) out[18u + 2u * runs] = at;
                runs++;
            }
            if (runs <= RT_RUNS) out[17u + 2u * runs]++;
            stray += in_block - RT_GUARD >= RT_PICTURE;     /* below the picture this wraps */
            sum = (sum ^ v) * 16777619u;
            last = at;
            total++;
            out[6u + r]++;
        }
    }
    __asm__ volatile("sync" ::: "memory");
    out[13] = stray; out[14] = runs; out[15] = sum; out[16] = last;
    /* out[17] stays 0: it keeps the runs on even words */
    const int wrong = control != 0u && (total != control || out[18] != want || stray != 0u);
    s_rt_sum[0] = total; s_rt_sum[1] = sum;
    s_rt_why = hang ? RT_HANG : !ran ? RT_REFUSED : total == 0u ? RT_NOWHERE : stray != 0u ? RT_OUTSIDE : wrong ? RT_CONTROL : 0u;
    if (!s_rt_quiet || s_rt_why != 0u) {
        const char *const again = s_rt_quiet ? "-again" : "";
        snprintf(name, sizeof(name), "%s%s", s_rt_name, again);
        hle_record(name, hang ? "TIMEOUT" : wrong ? "FAIL" : gq_status(), total, out, RT_WORDS);
        snprintf(name, sizeof(name), "%s%s-px", s_rt_name, again);
        hle_record(name, "PASS", total < 64u ? total : 64u, px, 64);
    }
    return s_rt_why == 0u;
}

static int rt_ready(void)
{
    return !gq_late() && !s_hle_stop_requested && rt_idle();
}

static int rt_submit(void)
{
    __asm__ volatile("sync" ::: "memory");
    return gq_submit(s_rt_name) && !s_gq_pending && s_gq_out[4] != GQ_WAIT_REJECTED;
}

/* As libgu writes an address: the low 24 bits, and the rest beside the width. */
static void rt_to(uint32_t address, uint32_t stride, uint32_t psm)
{
    gq_w(0x9cu, address); gq_w(0x9du, (address >> 24) << 16 | stride); gq_w(0xd2u, psm);
}

static void rt_sprite(uint32_t colour, uint32_t x, uint32_t w, uint32_t rows, uint32_t z)
{
    const uint32_t first = s_gq_v;
    gq_vert((float)x, 0, colour, (float)x, 0, (float)z);
    gq_vert((float)(x + w), (float)rows, colour, (float)(x + w), (float)rows, (float)z);
    gq_prim(6u, first);
}

static void rt_begin(void)
{
    gq_begin(3u, 3u, 64u, 6u, 0u, 11u, 0u);
    gq_w(0x16u, 511u | 255u << 10); gq_w(0xd5u, 511u | 255u << 10);
    gq_w(0xc7u, 0u); gq_w(0xcbu, 0u);
}

static void rt_op(uint32_t op, uint32_t w, uint32_t rows)
{
    static const uint32_t colour[RT_OPS] = {0xffd89048u, 0xff30c8a0u, 0xffffffffu, 0x80e8a860u};
    gq_w(0x1eu, op == RT_TEX);
    if (op == RT_CLEAR) gq_w(0xd3u, RT_CLEAR_MODE);
    if (op == RT_BLEND) { gq_w(0x21u, 1u); gq_w(0xdfu, 2u | 3u << 4); }
    rt_sprite(colour[op], 0, w, rows, 0);
    gq_w(0xd3u, 0u); gq_w(0x21u, 0u);
}

/* A block transfer from the texture, its rows as wide as the target's. */
static void rt_copy(uint32_t to, uint32_t stride, uint32_t psm, uint32_t w, uint32_t rows)
{
    const uint32_t from = GQ_PHYS(s_gq.tex);
    s_gq_n = 0; s_gq_v = 0;
    gq_w(0xb2u, from & 0xfffff0u); gq_w(0xb3u, (from >> 24) << 16 | stride);
    gq_w(0xb4u, to & 0xfffff0u); gq_w(0xb5u, (to >> 24) << 16 | stride);
    gq_w(0xebu, 0); gq_w(0xecu, 0); gq_w(0xeeu, (w - 1u) | (rows - 1u) << 10);
    gq_w(0xeau, psm == 3u);
}

static uint32_t rt_words(uint32_t psm, uint32_t pixels)
{
    return psm == 3u ? pixels : pixels / 2u;
}

/* One drawing of w x rows pixels; s_rt_name has its name. */
static int rt_draw(uint32_t to, uint32_t stride, uint32_t psm, uint32_t op, uint32_t w, uint32_t rows, int control)
{
    if (!rt_ready()) return 0;
    rt_begin();
    rt_to(to, stride, psm);
    rt_op(op, w, rows);
    return rt_finish(rt_submit(), to, control ? rt_words(psm, w * rows) : 0u);
}

static int rt_target(uint32_t r)
{
    static const char *const op_name[RT_OPS] = {"clear", "flat", "tex", "blend"};
    for (uint32_t psm = 0; psm < 4u; psm++) {
        for (uint32_t op = 0; op < RT_OPS; op++) {
            RT_NAME("%s-%s-%s", rt_target_name[r], rt_format[psm], op_name[op]);
            if (!rt_draw(rt_picture(r), 64u, psm, op, 16u, 4u, r == 0u)) return 0;
        }
    }
    return 1;
}

static int rt_copies(void)
{
    for (uint32_t r = 1; r < RT_REGIONS; r++) {
        if (!rt_ready()) return 0;
        RT_NAME("copy-%s", rt_target_name[r]);
        rt_copy(rt_picture(r), 64u, 3u, 16u, 4u);
        if (!rt_finish(rt_submit(), rt_picture(r), 64u)) return 0;
    }
    return 1;
}

static int rt_big(void)
{
    for (uint32_t k = 0; k < 4u; k++) {
        const uint32_t r = k & 2u ? RT_M098 : 0u, psm = k & 1u ? 3u : 0u, w = psm ? 256u : 512u;
        RT_NAME("big-%s-%s", rt_target_name[r], rt_format[psm]);
        if (!rt_draw(rt_picture(r), w, psm, RT_TEX, w, 64u, r == 0u)) return 0;
    }
    return 1;
}

/* One list that the CPU watches; s_rt_see.out has its words. */
static int rt_look(uint32_t copy, uint32_t at, uint32_t end, uint32_t w, uint32_t psm, uint32_t control)
{
    uint32_t *const o = s_rt_see.out;
    memset(&s_rt_see, 0, sizeof(s_rt_see));
    for (uint32_t i = 0; i < 6u; i++) o[i] = UINT32_MAX;
    s_rt_see.at[0] = at; s_rt_see.at[1] = at + end; s_rt_see.at[2] = rt_low(at); s_rt_see.at[3] = rt_low(at + end);
    if (copy) {
        rt_copy(at, w, psm, w, 64u);
    } else {
        rt_begin();
        rt_to(at, w, psm);
        rt_op(RT_FLAT, w, 64u);
    }
    *RT_AT(GQ_PHYS(s_rt_line)) = 0u;
    sceKernelDcacheWritebackInvalidateAll();
    s_rt_see.on = 1;
    const int ran = rt_submit();
    s_rt_see.on = 0;
    for (uint32_t i = 0; i < 4u; i++) o[6u + i] = *RT_CACHED(s_rt_see.at[i]);
    o[18] = *RT_CACHED(GQ_PHYS(s_rt_line)) == 0u;
    for (uint32_t i = 0; i < 4u; i++) o[10u + i] = *RT_AT(s_rt_see.at[i]);
    sceKernelDcacheWritebackInvalidateAll();    /* the cached lines were only read, so nothing is written back */
    for (uint32_t i = 0; i < 4u; i++) o[14u + i] = *RT_CACHED(s_rt_see.at[i]);
    o[19] = s_rt_see.old[0]; o[20] = s_rt_see.old[2];
    sceKernelDcacheWritebackInvalidateAll();
    return rt_finish(ran, at, control);
}

static int rt_see(void)
{
    static char name[48];
    static uint32_t first[21], times[6][RT_REPEATS];
    for (uint32_t k = 0; k < 8u; k++) {
        const uint32_t copy = k >> 2, r = k & 2u ? RT_M098 : 0u, psm = k & 1u ? 3u : 0u;
        const uint32_t w = (psm ? 64u : 128u) * (copy ? 1u : 4u), at = rt_picture(r), all = rt_words(psm, w * 64u);
        uint32_t sum[2] = {0, 0}, out[20] = {0}, done = 0;
        int go_on = 1;
        if (!rt_ready()) return 0;
        RT_NAME("see-%s-%s-%s", copy ? "copy" : "draw", rt_target_name[r], rt_format[psm]);
        while (go_on && done < RT_REPEATS && (done == 0u || rt_ready())) {
            s_rt_quiet = done != 0u;
            go_on = rt_look(copy, at, all * 4u - 4u, w, psm, r == 0u || copy ? all : 0u);
            s_rt_quiet = 0;
            if (done == 0u) {
                snprintf(name, sizeof(name), "%s-cpu", s_rt_name);
                hle_record(name, gq_status(), 0, s_rt_see.out, 21);
                memcpy(first, s_rt_see.out, sizeof(first));
                memcpy(sum, s_rt_sum, sizeof(sum));
            } else {
                out[1] += memcmp(first + 6, s_rt_see.out + 6, 15u * sizeof(uint32_t)) != 0 || memcmp(sum, s_rt_sum, sizeof(sum)) != 0;
            }
            for (uint32_t i = 0; i < 6u; i++) {         /* sorted as they come */
                uint32_t n = done;
                for (; n > 0u && times[i][n - 1u] > s_rt_see.out[i]; n--) times[i][n] = times[i][n - 1u];
                times[i][n] = s_rt_see.out[i];
            }
            done++;
        }
        out[0] = done;
        for (uint32_t i = 0; i < 6u; i++) {
            out[2u + 3u * i] = times[i][0]; out[3u + 3u * i] = times[i][done / 2u]; out[4u + 3u * i] = times[i][done - 1u];
        }
        snprintf(name, sizeof(name), "%s-times", s_rt_name);
        hle_record(name, go_on && done == RT_REPEATS ? "PASS" : "FAIL", 0, out, 20);
        if (!go_on) return 0;
    }
    return 1;
}

static int rt_read(void)
{
    static const char *const how_name[3] = {"one", "bare", "two"};
    for (uint32_t k = 0; k < 24u; k++) {
        const uint32_t r = k >= 12u ? RT_M098 : 0u, psm = k / 3u % 4u, how = k % 3u, from = rt_picture(r);
        if (!rt_ready()) return 0;
        RT_NAME("read-%s-%s-%s", rt_target_name[r], rt_format[psm], how_name[how]);
        rt_begin();
        rt_to(from, 64u, psm);
        rt_op(RT_TEX, 16u, 2u);
        int ran = 1;
        if (how == 2u) {
            ran = rt_submit();
            if (ran) rt_begin();
        } else if (how == 0u) {
            gq_w(0xccu, 0u); gq_w(0xcbu, 0u);
        }
        if (ran) {
            rt_to(rt_picture(0) + RT_PICTURE / 2u, 64u, psm);
            gq_w(0xa0u, from); gq_w(0xa8u, (from >> 8 & 0x000f0000u) | 64u); gq_w(0xc3u, psm);
            if (how == 2u) gq_w(0xcbu, 0u);
            rt_op(RT_TEX, 16u, 2u);
            ran = rt_submit();
        }
        if (!rt_finish(ran, 0u, 0u)) return 0;
    }
    return 1;
}

static int rt_high(void)
{
    static const uint8_t high[] = {0x08, 0x49, 0x44, 0x04, 0x00};
    for (uint32_t k = 0; k < 2u * sizeof(high); k++) {
        const uint32_t psm = k & 1u ? 3u : 0u;
        RT_NAME("hi-%02x-%s", high[k / 2u], rt_format[psm]);
        if (!rt_draw((rt_picture(RT_M098) & 0xffffffu) | (uint32_t)high[k / 2u] << 24, 64u, psm, RT_TEX, 16u, 4u, 0)) return 0;
    }
    return 1;
}

static int rt_depth(void)
{
    static const char *const op_name[4] = {"write", "clear", "test", "read"};
    for (uint32_t k = 0; k < 16u; k++) {
        const uint32_t r = k >= 8u ? RT_M098 : 0u, psm = k & 4u ? 3u : 0u, op = k & 3u;
        const uint32_t z = r ? rt_picture(r) : rt_picture(0) + RT_PICTURE * 3u / 4u;
        if (!rt_ready()) return 0;
        RT_NAME("z-%s-%s-%s", rt_target_name[r], rt_format[psm], op_name[op]);
        rt_begin();
        rt_to(rt_picture(0), 64u, psm);
        gq_w(0x9eu, z); gq_w(0x9fu, (z >> 24) << 16 | 64u);
        gq_w(0x1eu, 0u); gq_w(0x23u, 1u); gq_w(0xdeu, 1u); gq_w(0xe7u, op == 3u);
        if (op == 1u) {
            gq_w(0xd3u, 0x401u);
            rt_sprite(0xffffffffu, 0, 16u, 4u, 0x5678u);
            gq_w(0xd3u, 0u);
        } else if (op != 3u) {
            rt_sprite(0xff30c8a0u, 0, 16u, 4u, 0x1234u);
        }
        if (op >= 2u) gq_w(0xdeu, 7u);
        if (op == 2u) {
            rt_sprite(0xff0000f8u, 0, 8u, 4u, 0x1200u);
            rt_sprite(0xfff80000u, 8u, 8u, 4u, 0x1300u);
        }
        for (uint32_t x = 0; x < 16u && op == 3u; x++) {
            rt_sprite(0xff30c8a0u, x, 1u, 4u, x < 15u ? x * 0x1000u + 0x800u : 0xffffu);
        }
        if (!rt_finish(rt_submit(), 0u, 0u)) return 0;
    }
    return 1;
}

static int rt_cells(void)
{
    if (!rt_target(0) || !rt_copies()) return 0;
    RT_NAME("m098-first");
    if (!rt_draw(rt_picture(RT_M098), 64u, 3u, RT_CLEAR, 16u, 1u, 0)) return 0;
    if (!rt_target(RT_M098) || !rt_big() || !rt_see() || !rt_read()) return 0;
    for (uint32_t r = 1; r < RT_M098; r++) {
        if (!rt_target(r)) return 0;
    }
    return rt_depth() && rt_high();
}

static uint32_t rt_free(uint32_t from)
{
    uint32_t bad = 0;
    for (uint32_t r = from; r < RT_REGIONS; r++) {
        if (s_rt_uid[r] > 0) bad += sceKernelFreePartitionMemory(s_rt_uid[r]) < 0;
        s_rt_uid[r] = 0;
    }
    return bad;
}

/* The six blocks at one offset, which keeps them, and the two pictures in VRAM, inside one MiB; and the copy of VRAM. */
static int rt_own(void)
{
    uint32_t out[RT_REGIONS + 3u];
    int have = 0;
    for (s_rt_off = 0; s_rt_off < RT_VRAM_BYTES; s_rt_off += 0x10000u) {
        if ((s_rt_off & 0xfffffu) + RT_BLOCK > 0x100000u) continue;
        have = 1;
        for (uint32_t r = 1; r < RT_REGIONS && have; r++) {
            s_rt_uid[r] = sceKernelAllocPartitionMemory(2, "ge-ram-target", PSP_SMEM_Addr, RT_BLOCK,
                                                        (void *)(uintptr_t)rt_base(r));
            have = s_rt_uid[r] > 0 && (uint32_t)(uintptr_t)sceKernelGetBlockHeadAddr(s_rt_uid[r]) == rt_base(r);
        }
        if (have) break;
        (void)rt_free(1);
    }
    if (have) {
        s_rt_uid[0] = sceKernelAllocPartitionMemory(2, "ge-ram-target-save", PSP_SMEM_High, RT_VRAM_BYTES, NULL);
        s_rt_save = s_rt_uid[0] > 0 ? (uint32_t *)sceKernelGetBlockHeadAddr(s_rt_uid[0]) : NULL;
        have = s_rt_save != NULL;
    }
    for (uint32_t r = 0; r < RT_REGIONS; r++) out[r] = s_rt_uid[r] > 0 ? rt_picture(r) : (uint32_t)s_rt_uid[r];
    out[RT_REGIONS] = s_rt_off;
    out[RT_REGIONS + 1u] = GQ_PHYS(s_rt_save);
    out[RT_REGIONS + 2u] = GQ_PHYS(s_gq.tex);
    hle_record("layout", have ? "PASS" : "FAIL", 0, out, RT_REGIONS + 3u);
    return have;
}

/* Three calls that must be refused, and the SDK version this program runs under. */
static void rt_must_fail(void)
{
    uint32_t out[4];
    hle_step("must-fail");
    out[0] = (uint32_t)sceGeListSync(-1, 1);
    out[1] = (uint32_t)sceGeDrawSync(2);
    const SceUID twice = sceKernelAllocPartitionMemory(2, "ge-ram-target-twice", PSP_SMEM_Addr, 256u, (void *)(uintptr_t)rt_base(1));
    if (twice > 0) (void)sceKernelFreePartitionMemory(twice);
    out[2] = (uint32_t)twice;
    out[3] = (uint32_t)sceKernelGetCompiledSdkVersion();
    const int refused = (out[0] & out[1] & out[2]) >> 31 != 0u;
    hle_record("must-fail", refused ? "PASS" : "FAIL", 0, out, 4);
}

static int rt_screen_off(void)
{
    for (int slot = PSP_DISPLAY_SETBUF_IMMEDIATE; slot <= PSP_DISPLAY_SETBUF_NEXTFRAME; slot++) {
        void *top = NULL;
        int width, format;
        if (sceDisplayGetFrameBuf(&top, &width, &format, slot) < 0 || top != NULL) return 0;
    }
    return 1;
}

static int rt_run(void)
{
    volatile uint32_t *const vram = RT_AT(RT_VRAM);
    const uint32_t words = RT_VRAM_BYTES / 4u;
    hle_step("memory");
    if (!rt_idle() || !rt_screen_off() || sceGeEdramGetSize() != RT_VRAM_BYTES ||
        (uint32_t)(uintptr_t)sceGeEdramGetAddr() != RT_VRAM || !rt_own()) {
        (void)rt_free(0);
        s_gq_stop = 0xfffffff0u + RT_MEMORY;
        return 0;
    }
    rt_must_fail();
    hle_step("vram-save");
    sceKernelDcacheWritebackInvalidateAll();
    for (uint32_t i = 0; i < words; i++) s_rt_save[i] = vram[i];
    for (uint32_t r = 0; r < RT_REGIONS; r++) {
        volatile uint32_t *const p = RT_AT(rt_base(r));
        for (uint32_t i = 0; i < rt_size(r) / 4u; i++) p[i] = rt_bg(r);
    }
    for (uint32_t i = 0; i < 4096u; i++) {
        const uint32_t x = i & 63u, y = i >> 6;
        s_gq.tex[i] = gq_rgba(4u * x + 1u, 4u * y + 2u, 4u * (x ^ y) + 3u, 0x80u | x);
    }
    const int go_on = rt_cells();
    if (s_rt_why != 0u) s_gq_stop = 0xfffffff0u + s_rt_why;
    uint32_t back[2] = {UINT32_MAX, UINT32_MAX};
    const int idle = rt_idle();
    /* Also when the break made the GE idle: where the pixels went isn't known for certain. */
    if (!idle || s_rt_why == RT_HANG || s_rt_why == RT_NOWHERE) hle_need_restart(HLE_STEP_LINE("restart-needed"));
    if (idle) {                             /* or the GE may still draw: nothing is touched */
        hle_step("vram-restore");
        back[0] = 0;
        for (uint32_t i = 0; i < words; i++) vram[i] = s_rt_save[i];
        __asm__ volatile("sync" ::: "memory");
        for (uint32_t i = 0; i < words; i++) back[0] += vram[i] != s_rt_save[i];
        back[1] = rt_free(0);
    }
    hle_record("vram-restore", back[0] == 0u && back[1] == 0u ? "PASS" : "FAIL", 0, back, 2);
    return go_on;
}
#endif /* GE_CASE_RAM_TARGET */

#if PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS
/* ---- What a line shows along its way (PSP-GE-LINE-001, #3284) ----
 * PSP-GE-AALINE-001 and PSP-GE-EXACT-008 have the pixels a line draws. These cells ask what each of them shows: the texel,
 * the colour, the fog and the depth; and whether a strip draws the pixel at a corner between a 45-degree and a flatter
 * or steeper line.
 *
 * The lines: 12 directions, 0 to 11, of 0, 15, 30 ... 165 degrees (rows count down), with the longer axis x for 0 to 3 and 9 to
 * 11, else y. On it a line is 5, 16, 33 or 200 pixels long, on the other the whole number of pixels nearest to that angle.
 * Both ends lie on pixel centres (c), or a sixteenth further on the longer axis and a sixteenth back on the other (s). Drawn from its first
 * end (f) or from the other (b); each end keeps its texel, colour, depth and w.
 *
 * <cell> is <what>-<how>. How: thru, through mode; w1 and w2, transformed with that w at both ends; w14, with w 1 at the first
 * end and 4 at the other. What:
 *   z    one colour, and a depth from 1000 to 60000 (thru), 33768 to 51768 (w1), 32768 to 51518 (w14) or 45268 at both ends (w2): the
 *        plain line with the same ends
 *   tn   nearest texel; 45/64 of a texel to a pixel in u, 19/64 in v, from (3.25, 5.5)
 *   to   nearest texel; one to a pixel, u up from 0, v down to 0, so at every centre both lie between two texels
 *   su   smooth filter, tn's texels; blue has the weight of the odd column
 *   sv   the same; blue has the weight of the odd row
 *   lv   two levels, nearest in each and mixed, automatic; 80/64 and 48/64 of a texel to a pixel; blue has the weight of level 1
 *   co   smooth colour: red 0 to 255, green 255 to 0, blue 20 to 40
 *   fo   fog: red and green are the fog value, from 0.05 to 0.95 (w1) or 0.0375 to 0.9375 (w14); blue is 255
 *   an   antialiased, tn's texture, nearest
 *   as   antialiased, su's texture, smooth
 *   ac   antialiased, no texture: red, green and blue are the line's alpha
 * In the 64x64 texture, which repeats, column x and row y are red 4 x + 1 and green 4 y + 2; level 1 (32x32): 8 x + 1, 8 y + 2.
 *
 * `<cell>-<direction>-<f|b><c|s>`, 64 words: the lines of 5, 16 and 33 pixels, a head word and 6, 17 and 34 pixels each, then
 * 0xffffffff. `<cell>-<direction>-<fc|bs>-l<0..3>`, 51 words each: the line of 200, a head word, 201 pixels and two times 0xffffffff.
 *   head   bits 0 to 7 the place on the longer axis of the first pixel word; 8 to 15 how many pixels were drawn; 16 to 19
 *          how many shared their place on the longer axis with another (15: or more); 20 to 23 how many lay outside all
 *          lines of this list (15: or more; below row 63 they count with the next line of 200); 24 to 27 the
 *          direction; 28 whether the longer axis is y
 *   pixel  one for each place on the longer axis, upwards: bits 24 to 31 its place on the other axis, 0 to 23 its blue, green and red
 *          as drawn; z: bit 16 that there was colour, 0 to 15 the depth. 0xffffffff: no pixel (no pixel can have this value)
 * `<cell>-sum`: its lists; lists that did not end well; pixels; shared places; pixels outside; a checksum of its pixel records
 * (xor each word into 2166136261, times 16777619). `again-<cell>`: that cell drawn a second time at the end: its six
 * words then, and how many of them differ.
 *
 * `ln-thru-a-<n>`: the control, windows 0 to 47 of ge-exact-prims, in its own format, to be compared with its record.
 * `cn-<thru|w1>-<n>`: corners, in the same format: two windows of 16x16 pixels, a nibble a pixel, how often it was drawn (each adds 0x40).
 * Window 6 s + 3 k + o has strip k, a 45-degree and a flatter line: (48, 6.5), (44, 10.5), (36, 13) moved by (-35, -4), and (3.5, 17.5), (14.5, 12),
 * (18, 15.5) moved by (-3, -10); mirrored as s says: bit 0 x to 16 - x, bit 1 y to 16 - y, bit 2 x and y swapped; o: 0 the strip,
 * 1 the strip from its other end, 2 two lines of their own.
 * `cs-<a><b>-<o>`: 64 corners, at 8 + i/8, 8 + j/8 of a window of its own, word 8 j + i: the 4x4 pixels from (6, 6) on, two bits a pixel, upper
 * left lowest: how often it was drawn. The line to the corner comes from (+-5, +-5) beside it, a's bit 0: x minus, bit 1: y minus; the next
 * one goes to (+-5, +-2.5), or with b's bit 2 (+-2.5, +-5).
 *
 * `must-fail`: sceGeListSync of the list -1 and sceGeDrawSync in mode 2, which must be refused, or the program doesn't reach the PSP's own
 * functions; then the SDK version the program declares (it calls nothing to declare one). `none`: pixels changed by a list with
 * no primitive, by a line of length 0, and by a line of 16 pixels.
 *
 * No word may differ between two boots: no time, no address and no list number is recorded.
 *
 * VRAM 0x100000 to 0x13ffff (colour) and 0x180000 to 0x19ffff (depth) is saved, used and put back; `vram-restore`: words that are not
 * back. After a list that doesn't end nothing more is drawn, `skipped` says 0xfffffff5, and the program refuses to unload. */
#define LT_FB_WORDS 65536u
#define LT_SHORT_WORDS 16384u           /* the 64 rows with the short lines */
#define LT_ZB 0x00180000u
#define LT_ZB_WORDS 32768u
#define LT_Z_VIEW 0x00600000u           /* depth beside an 8888 picture, row by row (PSP-GE-DEPTHMAP-001) */
#define LT_NONE 0xffffffffu
#define LT_LONG 200u

enum { LT_Z, LT_TN, LT_TO, LT_SU, LT_SV, LT_LV, LT_CO, LT_FO, LT_AN, LT_AS, LT_AC };
enum { LT_THRU, LT_W1, LT_W2, LT_W14 };

static const char lt_what[11][3] = {"z", "tn", "to", "su", "sv", "lv", "co", "fo", "an", "as", "ac"};
static const char lt_how[4][5] = {"thru", "w1", "w2", "w14"};
/* what, how; the ones the renderers need most come first */
static const uint8_t lt_cells[31][2] = {
    {LT_Z, LT_THRU}, {LT_TN, LT_THRU}, {LT_TN, LT_W1}, {LT_TN, LT_W14}, {LT_TN, LT_W2}, {LT_AN, LT_THRU}, {LT_AC, LT_THRU},
    {LT_TO, LT_THRU}, {LT_TO, LT_W1}, {LT_TO, LT_W14}, {LT_SU, LT_THRU}, {LT_SV, LT_THRU}, {LT_SU, LT_W1}, {LT_SV, LT_W1},
    {LT_SU, LT_W14}, {LT_SV, LT_W14}, {LT_Z, LT_W1}, {LT_Z, LT_W14}, {LT_Z, LT_W2}, {LT_LV, LT_THRU}, {LT_LV, LT_W1},
    {LT_LV, LT_W14}, {LT_CO, LT_THRU}, {LT_CO, LT_W1}, {LT_CO, LT_W14}, {LT_FO, LT_W1}, {LT_FO, LT_W14}, {LT_AN, LT_W1},
    {LT_AN, LT_W14}, {LT_AS, LT_THRU}, {LT_AC, LT_W14},
};
/* The other axis for each pixel of the longer one, in 1/512. */
static const int16_t lt_slope[12] = {0, 137, 296, 512, 296, 137, 0, -137, -296, -512, -296, -137};

struct lt_line { float x[2], y[2]; uint32_t length, low; };     /* low: the longer axis's first pixel */

static uint32_t s_lt_save[LT_FB_WORDS + LT_ZB_WORDS];
static uint32_t s_lt_px[3][LT_LONG + 1u];
static uint32_t s_lt_sum[6];
static int s_lt_hang, s_lt_quiet;
static char s_lt_name[40];

#define LT_NAME(...) snprintf(s_lt_name, sizeof(s_lt_name), __VA_ARGS__)

static int lt_tall(uint32_t d)
{
    return d >= 4u && d <= 8u;
}

static struct lt_line lt_line_of(uint32_t d, uint32_t length, uint32_t at, uint32_t left, int beside)
{
    const int size = lt_slope[d] < 0 ? -lt_slope[d] : lt_slope[d], rise = ((int)length * size + 256) >> 9;
    const float near = (float)at + 0.5f + (beside ? 0.0625f : 0.0f), far = near + (float)length;
    const float from = (float)at + 0.5f - (beside ? 0.0625f : 0.0f) + (lt_slope[d] < 0 ? (float)rise : 0.0f);
    const float to = from + (float)(lt_slope[d] < 0 ? -rise : rise), x = (float)left;
    struct lt_line l = {.length = length, .low = at + (lt_tall(d) ? 0u : left)};
    l.x[0] = x + (lt_tall(d) ? from : near); l.x[1] = x + (lt_tall(d) ? to : far);
    l.y[0] = lt_tall(d) ? near : from; l.y[1] = lt_tall(d) ? far : to;
    return l;
}

static void lt_state(uint32_t what, uint32_t how)
{
    const uint32_t tex = GQ_PHYS(&s_gq.tex[what == LT_SV ? 4096u : what == LT_LV ? 8192u : 0u]), low = GQ_PHYS(&s_gq.tex[12288u]);
    gq_begin(3u, 3u, 64u, 6u, what == LT_SU || what == LT_SV || what == LT_AS ? 0x101u : what == LT_LV ? 0x006u : 0u, 11u, 0u);
    gq_w(0xa0u, tex); gq_w(0xa8u, (tex >> 8 & 0x000f0000u) | 64u); gq_w(0xb8u, 0x0606u); gq_w(0xc7u, 0u);
    if (what == LT_LV) {
        gq_w(0xa1u, low); gq_w(0xa9u, (low >> 8 & 0x000f0000u) | 32u); gq_w(0xb9u, 0x0505u); gq_w(0xc2u, 1u << 16);
    }
    gq_w(0xcbu, 0u);
    if (how != LT_THRU) gq_transform(how >= LT_W2);
    if (what == LT_Z || what == LT_CO || what == LT_FO || what == LT_AC) gq_w(0x1eu, 0u);
    if (what == LT_CO) gq_w(0x50u, 1u);
    if (what == LT_Z || what == LT_AC) { gq_w(0x23u, 1u); gq_w(0xdeu, 1u); gq_w(0xe7u, 0u); }
    if (what == LT_Z && how != LT_THRU) {       /* depth 32768 + 20000 z / w: z runs as the vertex has it, or as 1.25 w - 1.25 */
        gq_w(0x3eu, 0u);
        for (uint32_t i = 0; i < 16u; i++) {
            const int wz = how >= LT_W2;
            gq_wf(0x3fu, i == 0u || i == 5u || i == (wz ? 11u : 15u) ? 1.0f : i == 10u ? (wz ? 1.25f : 1.0f) : i == 14u && wz ? -1.25f : 0.0f);
        }
        gq_wf(0x44u, 20000.0f);
    }
    if (what == LT_FO) {
        gq_w(0x1fu, 1u); gq_w(0xcfu, 0x00ff0000u);
        gq_wf(0xcdu, how == LT_W14 ? -0.875f : 0.0f); gq_wf(0xceu, how == LT_W14 ? 0.3f : 1.0f);
    }
    if (what == LT_AN || what == LT_AS || what == LT_AC) gq_w(0x25u, 1u);
    if (what == LT_AC) { gq_w(0x21u, 1u); gq_w(0xdfu, 0xa2u); gq_w(0xe1u, 0u); }    /* source times its alpha, nothing of what is there */
}

static void lt_put(const struct lt_line *l, uint32_t what, uint32_t how, int back)
{
    const float n = (float)l->length, first[2] = {what == LT_TO ? 0.0f : 3.25f, what == LT_TO ? n : 5.5f};
    const float step[2] = {what == LT_TO ? 1.0f : what == LT_LV ? 1.25f : 0.703125f, what == LT_TO ? -1.0f : what == LT_LV ? 0.75f : 0.296875f};
    const uint32_t from = s_gq_v;
    for (uint32_t i = 0; i < 2u; i++) {
        const uint32_t e = i ^ (uint32_t)back;
        const float w = how == LT_W14 && e ? 4.0f : how == LT_W2 ? 2.0f : 1.0f;
        const float u = first[0] + (e ? n * step[0] : 0.0f), v = first[1] + (e ? n * step[1] : 0.0f);
        const uint32_t colour = what != LT_CO ? 0xffffffffu : e ? 0xff2800ffu : 0xff14ff00u;
        if (how == LT_THRU) {
            gq_vert(u, v, colour, l->x[e], l->y[e], what == LT_Z ? (e ? 60000.0f : 1000.0f) : 1.0f);
        } else {
            const float z = how != LT_W1 ? w : e ? 0.95f : 0.05f;
            gq_vert(u / 64.0f, v / 64.0f, colour, (l->x[e] / 128.0f - 1.0f) * w, (l->y[e] / 128.0f - 1.0f) * w, z);
        }
    }
    gq_prim(1u, from);
}

static int lt_ready(void)
{
    return !gq_late() && !s_hle_stop_requested && !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
}

/* Runs the list. 0: nothing more may be drawn. */
static int lt_submit(void)
{
    __asm__ volatile("sync" ::: "memory");
    const int ok = gq_submit(NULL) && !s_gq_pending && s_gq_out[4] <= GQ_WAIT_FREED;
    if (s_gq_out[4] == GQ_WAIT_DEADLINE || s_gq_pending) s_lt_hang = 1;
    s_lt_sum[0]++;
    s_lt_sum[1] += !ok;
    return ok;
}

/* Takes the picture into s_lt_px and heads[], and makes it empty again. */
static void lt_take(uint32_t d, uint32_t what, const struct lt_line *l, uint32_t lines, uint32_t *heads)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    volatile uint16_t *const z = (volatile uint16_t *)(uintptr_t)GQ_VRAM(LT_Z_VIEW + LT_ZB);
    const int depth = what == LT_Z || what == LT_AC;
    uint32_t drawn[3] = {0, 0, 0}, shared[3] = {0, 0, 0}, outside = 0;
    memset(s_lt_px, 0xff, sizeof(s_lt_px));
    for (uint32_t i = 0; i < (lines == 3u ? LT_SHORT_WORDS : LT_FB_WORDS); i++) {
        const uint32_t colour = fb[i], far = depth ? z[i] : 0u, x = i & 255u, y = i >> 8;
        if ((colour | far) == 0u) continue;
        fb[i] = 0u;
        if (depth) z[i] = 0u;
        const uint32_t n = lines == 1u ? 0u : x >> 6, along = lt_tall(d) ? y : x;
        if (n >= lines || along < l[n].low || along - l[n].low > l[n].length) { outside++; continue; }
        uint32_t *const px = &s_lt_px[n][along - l[n].low];
        drawn[n]++;
        if (*px != LT_NONE) { shared[n]++; continue; }
        *px = (lt_tall(d) ? x : y) << 24 | (what == LT_Z ? (uint32_t)(colour != 0u) << 16 | far : colour & 0x00ffffffu);
    }
    for (uint32_t n = 0; n < lines; n++) {
        heads[n] = l[n].low | (drawn[n] < 255u ? drawn[n] : 255u) << 8 | (shared[n] < 15u ? shared[n] : 15u) << 16
                 | (outside < 15u ? outside : 15u) << 20 | d << 24 | (uint32_t)lt_tall(d) << 28;
        s_lt_sum[2] += drawn[n]; s_lt_sum[3] += shared[n];
    }
    s_lt_sum[4] += outside;
}

static void lt_write(const char *name, const uint32_t *words, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) s_lt_sum[5] = (s_lt_sum[5] ^ words[i]) * 16777619u;
    if (!s_lt_quiet) hle_record(name, gq_status(), 0, words, count);
}

/* One direction of a cell: the short lines four times, the long one twice. */
static int lt_direction(uint32_t what, uint32_t how, uint32_t d)
{
    static const uint32_t length[3] = {5u, 16u, 33u};
    static uint32_t words[204];
    struct lt_line l[3];
    uint32_t heads[3];
    char name[24];
    for (uint32_t k = 0; k < 6u; k++) {
        const uint32_t lines = k < 4u ? 3u : 1u, back = k < 4u ? k >> 1 : k & 1u, beside = k & 1u;
        if (!lt_ready()) return 0;
        lt_state(what, how);
        for (uint32_t n = 0; n < lines; n++) {
            l[n] = lines == 3u ? lt_line_of(d, length[n], 8u, 64u * n, (int)beside) : lt_line_of(d, LT_LONG, 20u, 0u, (int)beside);
            lt_put(&l[n], what, how, (int)back);
        }
        if (!lt_submit()) return 0;
        lt_take(d, what, l, lines, heads);
        memset(words, 0xff, sizeof(words));
        for (uint32_t n = 0, at = 0; n < lines; n++) {
            words[at++] = heads[n];
            memcpy(&words[at], s_lt_px[n], (l[n].length + 1u) * sizeof(uint32_t));
            at += l[n].length + 1u;
        }
        snprintf(name, sizeof(name), "%s-%s-%u-%c%c", lt_what[what], lt_how[how], (unsigned int)d, back ? 'b' : 'f', beside ? 's' : 'c');
        if (lines == 3u) {
            lt_write(name, words, 64u);
            continue;
        }
        for (uint32_t part = 0; part < 4u; part++) {
            LT_NAME("%s-l%u", name, (unsigned int)part);
            lt_write(s_lt_name, &words[51u * part], 51u);
        }
    }
    return 1;
}

static int lt_cell(uint32_t what, uint32_t how)
{
    int ok = 1;
    LT_NAME("%s-%s", lt_what[what], lt_how[how]);
    hle_step(s_lt_name);
    memset(s_lt_sum, 0, sizeof(s_lt_sum));
    s_lt_sum[5] = 2166136261u;
    for (uint32_t d = 0; d < 12u && ok; d++) ok = lt_direction(what, how, d);
    LT_NAME("%s-%s-sum", lt_what[what], lt_how[how]);
    if (!s_lt_quiet) hle_record(s_lt_name, ok ? "PASS" : "FAIL", 0, s_lt_sum, 6);
    return ok;
}

/* The pictures of corners: each drawing adds 0x40. */
static void lt_add_state(int transformed)
{
    gq_begin(3u, 3u, 64u, 6u, 0u, 11u, 0u);
    gq_w(0x1eu, 0u);
    if (transformed) gq_transform(0);
    gq_w(0x21u, 1u); gq_w(0xdfu, 0xaau); gq_w(0xe0u, 0xffffffu); gq_w(0xe1u, 0xffffffu);
}

static void lt_add_vert(int transformed, float x, float y)
{
    gq_vert(0.0f, 0.0f, 0xff404040u, transformed ? x / 128.0f - 1.0f : x, transformed ? y / 128.0f - 1.0f : y, 0.0f);
}

/* Three points: the strip, the strip from its other end, or two lines. */
static void lt_add_corner(int transformed, uint32_t order, const float *p)
{
    static const uint8_t pick[3][4] = {{0, 1, 2, 0}, {2, 1, 0, 0}, {0, 1, 1, 2}};
    const uint32_t first = s_gq_v;
    for (uint32_t i = 0; i < (order == 2u ? 4u : 3u); i++) lt_add_vert(transformed, p[2u * pick[order][i]], p[2u * pick[order][i] + 1u]);
    gq_prim(order == 2u ? 1u : 2u, first);
}

static uint32_t lt_times(uint32_t x, uint32_t y)
{
    return ((((volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB))[y * 256u + x] & 255u) + 16u) / 64u;
}

static void lt_empty(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    for (uint32_t i = 0; i < LT_FB_WORDS; i++) fb[i] = 0u;
}

/* 48 windows of 16x16 pixels, two to a record, as gp_run_lines writes them. */
static void lt_windows(const char *name)
{
    for (uint32_t w = 0; w < 48u; w++) {
        if (!(w & 1u)) memset(s_gq_row, 0, sizeof(s_gq_row));
        for (uint32_t i = 0; i < 256u; i++) {
            s_gq_row[(w & 1u) * 32u + i / 8u] |= (lt_times(w % 16u * 16u + i % 16u, w / 16u * 16u + i / 16u) & 15u) << (4u * (i % 8u));
        }
        if (!(w & 1u)) continue;
        LT_NAME("%s-%u", name, (unsigned int)(w / 2u));
        hle_record(s_lt_name, gq_status(), 0, s_gq_row, 64);
    }
    lt_empty();
}

static int lt_control(void)
{
    hle_step("ln-thru-a");
    if (!lt_ready()) return 0;
    lt_add_state(0);
    for (uint32_t w = 0; w < 48u; w++) {
        const uint8_t *const p = gp_lines[w / 2u];
        const uint32_t first = s_gq_v;
        for (uint32_t i = 0; i < 2u; i++) {
            const uint32_t k = i ^ (w & 1u);
            lt_add_vert(0, (float)(w % 16u * 16u) + (float)p[2u * k] / 4.0f, (float)(w / 16u * 16u) + (float)p[2u * k + 1u] / 4.0f);
        }
        gq_prim(1u, first);
    }
    if (!lt_submit()) return 0;
    lt_windows("ln-thru-a");
    return 1;
}

static int lt_corners(int transformed)
{
    static const float strip[2][6] = {{13.0f, 2.5f, 9.0f, 6.5f, 1.0f, 9.0f}, {0.5f, 7.5f, 11.5f, 2.0f, 15.0f, 5.5f}};
    const char *const name = transformed ? "cn-w1" : "cn-thru";
    hle_step(name);
    if (!lt_ready()) return 0;
    lt_add_state(transformed);
    for (uint32_t w = 0; w < 48u; w++) {
        const uint32_t mirror = w / 6u;
        float p[6];
        for (uint32_t i = 0; i < 3u; i++) {
            const float *const from = &strip[w / 3u & 1u][2u * i];
            const float x = mirror & 1u ? 16.0f - from[0] : from[0], y = mirror & 2u ? 16.0f - from[1] : from[1];
            p[2u * i] = (float)(w % 16u * 16u) + (mirror & 4u ? y : x);
            p[2u * i + 1u] = (float)(w / 16u * 16u) + (mirror & 4u ? x : y);
        }
        lt_add_corner(transformed, w % 3u, p);
    }
    if (!lt_submit()) return 0;
    lt_windows(name);
    return 1;
}

static int lt_sweep(void)
{
    hle_step("cs");
    for (uint32_t c = 0; c < 32u; c++) {
        const uint32_t a = c >> 3, b = c & 7u;
        const float dx = b & 4u ? 2.5f : 5.0f, dy = b & 4u ? 5.0f : 2.5f;
        if (!lt_ready()) return 0;
        lt_add_state(0);
        for (uint32_t w = 0; w < 192u; w++) {
            const float x = (float)(w % 16u * 16u + 8u) + (float)(w & 7u) / 8.0f, y = (float)(w / 16u * 16u + 8u) + (float)(w >> 3 & 7u) / 8.0f;
            const float p[6] = {x + (a & 1u ? -5.0f : 5.0f), y + (a & 2u ? -5.0f : 5.0f), x, y, x + (b & 1u ? -dx : dx), y + (b & 2u ? -dy : dy)};
            lt_add_corner(0, w >> 6, p);
        }
        if (!lt_submit()) return 0;
        for (uint32_t o = 0; o < 3u; o++) {
            for (uint32_t i = 0; i < 64u; i++) {
                const uint32_t w = 64u * o + i;
                s_gq_row[i] = 0;
                for (uint32_t k = 0; k < 16u; k++) {
                    s_gq_row[i] |= (lt_times(w % 16u * 16u + 6u + k % 4u, w / 16u * 16u + 6u + k / 4u) & 3u) << (2u * k);
                }
            }
            LT_NAME("cs-%u%u-%u", (unsigned int)a, (unsigned int)b, (unsigned int)o);
            hle_record(s_lt_name, gq_status(), 0, s_gq_row, 64);
        }
        lt_empty();
    }
    return 1;
}

static int lt_refused(void)
{
    uint32_t out[3];
    hle_step("must-fail");
    out[0] = (uint32_t)sceGeListSync(-1, 1);
    out[1] = (uint32_t)sceGeDrawSync(2);
    out[2] = (uint32_t)sceKernelGetCompiledSdkVersion();
    hle_record("must-fail", (out[0] & out[1]) >> 31 ? "PASS" : "FAIL", 0, out, 3);
    for (uint32_t k = 0; k < 3u; k++) {
        volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
        if (!lt_ready()) return 0;
        lt_add_state(0);
        if (k != 0u) {
            lt_add_vert(0, 8.5f, 8.5f); lt_add_vert(0, k == 1u ? 8.5f : 24.5f, 8.5f);
            gq_prim(1u, 0u);
        }
        if (!lt_submit()) return 0;
        out[k] = 0;
        for (uint32_t i = 0; i < LT_FB_WORDS; i++) out[k] += fb[i] != 0u;
        lt_empty();
    }
    hle_record("none", "PASS", 0, out, 3);
    return 1;
}

static int lt_draw_all(void)
{
    uint32_t first[2][6], out[7];
    if (!lt_refused() || !lt_control() || !lt_corners(0) || !lt_corners(1) || !lt_sweep()) return 0;
    for (uint32_t i = 0; i < 31u; i++) {
        if (!lt_cell(lt_cells[i][0], lt_cells[i][1])) return 0;
        if (i == 1u || i == 3u) memcpy(first[i >> 1], s_lt_sum, sizeof(s_lt_sum));
    }
    for (uint32_t k = 0; k < 2u; k++) {         /* tn-thru and tn-w14 */
        const uint8_t *const c = lt_cells[2u * k + 1u];
        s_lt_quiet = 1;
        const int ok = lt_cell(c[0], c[1]);
        s_lt_quiet = 0;
        out[6] = 0;
        for (uint32_t i = 0; i < 6u; i++) { out[i] = s_lt_sum[i]; out[6] += s_lt_sum[i] != first[k][i]; }
        LT_NAME("again-%s-%s", lt_what[c[0]], lt_how[c[1]]);
        hle_record(s_lt_name, ok ? "PASS" : "FAIL", 0, out, 7);
        if (!ok) return 0;
    }
    return 1;
}

static int lt_run(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    volatile uint32_t *const zb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(LT_ZB);
    hle_step("vram-save");
    if (sceGeDrawSync(1) != PSP_GE_LIST_DONE) return 0;
    for (uint32_t i = 0; i < LT_FB_WORDS; i++) { s_lt_save[i] = fb[i]; fb[i] = 0u; }
    for (uint32_t i = 0; i < LT_ZB_WORDS; i++) { s_lt_save[LT_FB_WORDS + i] = zb[i]; zb[i] = 0u; }
    for (uint32_t i = 0; i < 4096u; i++) {
        const uint32_t x = i & 63u, y = i >> 6, texel = gq_rgba(4u * x + 1u, 4u * y + 2u, 0u, 255u);
        s_gq.tex[i] = texel | (x & 1u ? 0x00ff0000u : 0u);
        s_gq.tex[4096u + i] = texel | (y & 1u ? 0x00ff0000u : 0u);
        s_gq.tex[8192u + i] = texel;
        if (i < 1024u) s_gq.tex[12288u + i] = gq_rgba(8u * (i & 31u) + 1u, 8u * (i >> 5) + 2u, 255u, 255u);
    }
    const int go_on = lt_draw_all();
    uint32_t back = UINT32_MAX;
    const int idle = !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
    if (s_lt_hang) s_gq_stop = 0xfffffff5u;
    if (!idle || s_lt_hang) hle_need_restart(HLE_STEP_LINE("restart-needed"));
    if (idle) {                         /* or the GE may still draw: nothing is touched */
        hle_step("vram-restore");
        back = 0;
        for (uint32_t i = 0; i < LT_FB_WORDS; i++) fb[i] = s_lt_save[i];
        for (uint32_t i = 0; i < LT_ZB_WORDS; i++) zb[i] = s_lt_save[LT_FB_WORDS + i];
        __asm__ volatile("sync" ::: "memory");
        for (uint32_t i = 0; i < LT_FB_WORDS; i++) back += fb[i] != s_lt_save[i];
        for (uint32_t i = 0; i < LT_ZB_WORDS; i++) back += zb[i] != s_lt_save[LT_FB_WORDS + i];
    }
    hle_record("vram-restore", back == 0u ? "PASS" : "FAIL", 0, &back, 1);
    return go_on;
}
#endif /* GE_CASE_LINE_TEXELS */

#if PSP_ORACLE_CASE == GE_CASE_WIDE
/* ---- Columns past 511 (PSP-GE-WIDE-001, #6300) ----
 * PSP-GE-TALL-001 turned by 90 degrees: where does a pixel go whose column is past 511, or past the width of its buffer, and do the
 * depth test, a blend and a texture read use the same place there? And what does a block transfer copy when its width is
 * over 1024, or 0?
 *
 * Everything drawn lies in rows 1 to 4, from column 480 up to 1040; REGION2 and SCISSOR2 end at 1023 at most. Each pixel's colour is a number
 * that names it: its column less 480, modulo 512, and its row times 512, so 0x200 to 0x9ff. What the memory holds before a list is
 * 0xbb in every byte. An index i below counts pixels (or depth values) from the picture's first one; "its place" is
 * row * width + column. The picture is at 0x04040000, its depth at 0x04140000, each in 64 KiB of its own; a small picture for the
 * texture cells is at 0x04080000. The largest place is 4 * 2040 + 1025, so no draw leaves these 64 KiB, or the 2 MiB.
 *
 *   w1024-<format>-<shape>-<r>-<s>   a width of 1024, REGION2 to column r and SCISSOR2 to column s
 *   w<width>-<format>-<shape>-<e>    the widths 512, 768, 1000, 1032, 1536 and 2040, both to column e. Formats 5551 and 4444 have three
 *                            shapes, at 512 and 1024
 *   past-<width>-<format>-<shape>   columns 880 to 911 only, so nothing of it is inside the width
 * Shapes: sprite, tri (two triangles), ttri (the same, transformed), line (four) and points take the number from a 512x8 texture, nearest;
 * flat is a sprite in white without a texture; clear a white sprite in clear mode; strips are sprites of 16 columns in
 * clear mode, and their colour names their first column.
 *   zw-<format>-<width>-<zwidth>   those strips without clear mode, depth written, the number also as depth
 *   zc-<format>-<width>-<zwidth>   the same in clear mode, depth alone
 *   zt-<format>-<width>-<zwidth>-<a|b>   which depth value the test reads: columns 480 to 983 (a) or 520 to 1023 (b), 17 lists with
 *                            GEQUAL against a depth buffer in which value i is 0xffff if bit 0, 1 ... 14 of i is set, else 0; then
 *                            one where all are 0 and one where all are 0xffff
 *   bl-<format>-<width>-<a|b>   which pixel a blend reads: every pixel i holds i (565: modulo 2048), and the draw adds blue 0x40
 *   tx-<format>-<width>-<lo|hi>   which texel: every pixel i holds i; 512x4 of them, from column 0 (lo) or 512 (hi) on, become a small
 *                            picture of width 512. The width is TEXBUFWIDTH's
 *   cp-<16|32>-<src|dst>-<ram|vram>-<stride>   a block transfer of 16x3 pixels; the source or the destination has this
 *                            stride and is in this memory, the other side has 64. src goes to video memory, dst comes from the program's own block
 *   cx-<16|32>-<src|dst>-<x>-<stride>   the same in that block, with this x position
 *   cp-...-0                 stride 0, the last cells
 *   ctl-<format>             the control: a sprite of 16x4 pixels inside all limits. If they aren't in their places, nothing else is drawn
 *
 * `<cell>`, 32 words: [0] pixels changed in the picture's 64 KiB (transfers: in the destination's 32 KiB); [1] words changed
 * anywhere else in video memory or in the block; [2] a checksum (xor each changed pixel's index, then its value into 2166136261, times
 * 16777619 each time); [3] changed pixels in the place that they name (columns n and n + 512 have the same number, and either
 * counts); [4] changed pixels in another place; [5] the index and [6] the value of the first of those; [7] runs of changed pixels; then index and
 * length of the first 12 runs. flat and clear name no place: their 3 to 6 are 0. bl: a pixel is in its place if it kept its own number. tx: if
 * it shows the number of the place row * width + column. cp and cx: if it shows the source's place of the same row and column.
 * `<cell>-px`, 64 words: rows 1 to 4 (tx: 0 to 3), 16 words each: the pixels at the places of the columns 479, 480, 510 to 513, 766 to
 * 769, 999, 1000 and 1022 to 1025, changed or not; 0xffffffff: that column isn't in the small picture. cp and cx: the first 64 changed
 * pixels, then 0xffffffff. `<cell>-z` and `-z-px` (zw, zc): the same for the depth buffer.
 * `zt-...`, 8 words: pixels drawn against 0; against 0xffff; a checksum of the indices read; pixels that read their own place,
 * row * zwidth + column; pixels that read another; the first of those, column | row << 16; the index it read; changed pixels that name no pixel of
 * the draw. `-px`: the index read at the columns above, 0xffffffff outside the draw.
 *
 * `must-fail`: sceGeListSync of the list -1 and sceGeDrawSync in mode 2, which must be refused, or the program doesn't reach the PSP's own
 * functions; then the SDK version the program declares (it calls nothing to declare one); then the words that a list without a
 * primitive changed in video memory. PASS says that a list finished; the pixels are observations.
 *
 * No word may differ between two boots: no time, no address and no list number is recorded.
 *
 * All 2 MiB of video memory are saved and put back; `vram-restore`: words that are not back. The program's block is 64 KiB, source and destination,
 * with 16 KiB before and after it. Nothing more runs, and `skipped` says so: 0xfffffff1 a transfer into the block changed nothing, f2 it
 * changed something beside its destination, f3 a control, f5 a list that doesn't end, f6 a list that is refused. After f1, f2 and f5
 * the program asks for a restart and refuses to unload. */
#define WW_P 0x00040000u
#define WW_SMALL 0x00080000u
#define WW_Z 0x00140000u
#define WW_ZONE 0x10000u
#define WW_HALF 0x8000u
#define WW_GUARD 0x4000u
#define WW_VRAM_WORDS 0x80000u
#define WW_BG 0xbbbbbbbbu
#define WW_NONE 0xffffffffu
#define WW_NO_ZONE 0x80000000u
#define WW_X0 480u
#define WW_X1 1040u

enum { WW_SPRITE, WW_FLAT, WW_TRI, WW_TTRI, WW_LINE, WW_POINTS, WW_CLEAR, WW_STRIPS, WW_SHAPES };
enum { WW_TEXEL, WW_STRIP, WW_ONE, WW_ADD, WW_READ };           /* how a pixel names its place */
enum { WW_EMPTY, WW_NUMBER, WW_NUMBER11 };                      /* what the memory held before */
enum { WW_NOWHERE = 1, WW_OUTSIDE, WW_CONTROL, WW_HANG = 5, WW_REFUSED };

static const char *const ww_shape[WW_SHAPES] = {"sprite", "flat", "tri", "ttri", "line", "points", "clear", "strips"};
static const char *const ww_format[4] = {"565", "5551", "4444", "8888"};
static const uint16_t ww_cols[16] = {479, 480, 510, 511, 512, 513, 766, 767, 768, 769, 999, 1000, 1022, 1023, 1024, 1025};
/* width and depth width */
static const uint16_t ww_widths[9][2] = {
    {512, 512}, {768, 768}, {1000, 1000}, {1024, 1024}, {1032, 1032}, {1536, 1536}, {2040, 2040}, {1024, 512}, {512, 1024},
};
static uint32_t s_ww_save[WW_VRAM_WORDS];
static uint32_t s_ww_block[(2u * WW_GUARD + WW_ZONE) / 4u] __attribute__((aligned(64)));
static uint32_t s_ww_why;
static char s_ww_name[48];
#ifndef WW_RAM                       /* a host check maps it elsewhere */
#define WW_RAM ((uintptr_t)(GQ_PHYS(s_ww_block) | 0x40000000u))
#endif
#define WW_NAME(...) snprintf(s_ww_name, sizeof(s_ww_name), __VA_ARGS__)

static uint32_t ww_get(uintptr_t base, uint32_t psm, uint32_t i)
{
    return psm == 3u ? ((volatile uint32_t *)base)[i] : ((volatile uint16_t *)base)[i];
}

static void ww_put(uintptr_t base, uint32_t psm, uint32_t i, uint32_t v)
{
    if (psm == 3u) ((volatile uint32_t *)base)[i] = v;
    else ((volatile uint16_t *)base)[i] = (uint16_t)v;
}

static uint32_t ww_held(uint32_t back, uint32_t psm, uint32_t i)
{
    if (back == WW_EMPTY) return psm == 3u ? WW_BG : WW_BG & 0xffffu;
    return psm == 3u ? (WW_BG & 0xff000000u) | i : back == WW_NUMBER11 ? i & 2047u : i;
}

static void ww_fill(uintptr_t base, uint32_t bytes, uint32_t back, uint32_t psm)
{
    for (uint32_t i = 0; i < bytes / (psm == 3u ? 4u : 2u); i++) ww_put(base, psm, i, ww_held(back, psm, i));
    __asm__ volatile("sync" ::: "memory");
}

/* Changed words of video memory outside two zones, put back. */
static uint32_t ww_elsewhere(uint32_t zone, uint32_t other)
{
    volatile uint32_t *const vram = (volatile uint32_t *)(uintptr_t)GQ_VRAM(0u);
    uint32_t n = 0;
    for (uint32_t i = 0; i < WW_VRAM_WORDS; i++) {
        if (vram[i] == WW_BG || i * 4u - zone < WW_ZONE || i * 4u - other < WW_ZONE) continue;
        vram[i] = WW_BG;
        n++;
    }
    return n;
}

static int ww_ready(void)
{
    return s_ww_why == 0u && !gq_late() && !s_hle_stop_requested && !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
}

/* `step`: write a step line with the cell's name. Returns 0, with a record, when the list didn't end. */
static int ww_submit(int step)
{
    __asm__ volatile("sync" ::: "memory");
    const int ended = gq_submit(step ? s_ww_name : NULL);
    if (ended && !s_gq_pending && s_gq_out[4] <= GQ_WAIT_FREED) return 1;
    s_ww_why = s_gq_out[4] == GQ_WAIT_REJECTED ? WW_REFUSED : WW_HANG;
    hle_record(s_ww_name, s_ww_why == WW_HANG ? "TIMEOUT" : "FAIL", s_ww_why, NULL, 0);
    return 0;
}

/* Is pixel i, with this value, in the place that it names? `add`: the first texel's place, for WW_READ. */
static int ww_in_place(uint32_t names, uint32_t psm, uint32_t width, uint32_t add, uint32_t i, uint32_t v)
{
    if (names == WW_ADD) return v == (ww_held(WW_NUMBER11, psm, i) | (psm == 3u ? 0x400000u : 0x4000u));
    if (names == WW_READ) return (v & 0xffffffu) == (i >> 9) * width + (i & 511u) + add;
    const uint32_t row = v >> 9 & 7u, d = i - (row * width + WW_X0 + (v & 511u));
    const uint32_t off = names == WW_STRIP ? d & ~15u : d;
    return row - 1u < 4u && (off == 0u || (off == 512u && (v & 511u) < WW_X1 - WW_X0 - 512u));
}

/* The two records of one picture, and the background back. */
static uint32_t ww_report(const char *tail, uintptr_t base, uint32_t psm, uint32_t back, uint32_t names, uint32_t width,
                          uint32_t add, uint32_t elsewhere)
{
    static uint32_t out[32];
    static char name[64];
    uint32_t last = WW_NONE - 1u, sum = 2166136261u;
    memset(out, 0, sizeof(out));
    out[1] = elsewhere;
    for (uint32_t i = 0; i < WW_ZONE / (psm == 3u ? 4u : 2u); i++) {
        const uint32_t v = ww_get(base, psm, i);
        if (v == ww_held(back, psm, i)) continue;
        out[0]++;
        sum = (sum ^ i) * 16777619u;
        sum = (sum ^ v) * 16777619u;
        if (names != WW_ONE) {
            if (ww_in_place(names, psm, width, add, i, v)) {
                out[3]++;
            } else if (out[4]++ == 0u) {
                out[5] = i; out[6] = v;
            }
        }
        if (i != last + 1u && ++out[7] <= 12u) out[6u + 2u * out[7]] = i;
        if (out[7] <= 12u) out[7u + 2u * out[7]]++;
        last = i;
    }
    out[2] = sum;
    for (uint32_t k = 0; k < 64u; k++) {
        const uint32_t col = ww_cols[k & 15u], row = k >> 4;
        if (names == WW_READ) s_gq_row[k] = col - add % 1024u < 512u ? ww_get(base, psm, row * 512u + col - add % 1024u) : WW_NONE;
        else s_gq_row[k] = ww_get(base, psm, (row + 1u) * width + col);
    }
    snprintf(name, sizeof(name), "%s%s", s_ww_name, tail);
    hle_record(name, gq_status(), 0, out, 32);
    snprintf(name, sizeof(name), "%s%s-px", s_ww_name, tail);
    hle_record(name, "PASS", 0, s_gq_row, 64);
    ww_fill(base, WW_ZONE, WW_EMPTY, 3u);
    return out[3] == out[0] && elsewhere == 0u ? out[0] : 0u;
}

/* The colour that the format stores as the number n. */
static uint32_t ww_colour(uint32_t psm, uint32_t n)
{
    if (psm == 3u) return 0xff000000u | n;
    if (psm == 0u) return gq_rgba((n & 31u) * 33u >> 2, (n >> 5 & 63u) * 65u >> 4, (n >> 11) * 33u >> 2, 255u);
    if (psm == 1u) return gq_rgba((n & 31u) * 33u >> 2, (n >> 5 & 31u) * 33u >> 2, (n >> 10 & 31u) * 33u >> 2, 255u);
    return gq_rgba((n & 15u) * 17u, (n >> 4 & 15u) * 17u, (n >> 8 & 15u) * 17u, 255u);
}

/* The state of every draw: the texture of numbers, the picture and its depth, both at `width`. */
static void ww_begin(uint32_t psm, uint32_t width, uint32_t zwidth, uint32_t region, uint32_t scissor)
{
    for (uint32_t i = 0; i < 4096u; i++) {
        if (psm == 3u) s_gq.tex[i] = 0xff000000u | i;
        else ((uint16_t *)s_gq.tex)[i] = (uint16_t)i;
    }
    gq_begin(psm, psm, 512u, 9u, 0u, 11u, 0u);
    gq_w(0xb8u, 0x0309u); gq_w(0xc7u, 0u);
    gq_w(0x9cu, WW_P); gq_w(0x9du, width); gq_w(0x9eu, WW_Z); gq_w(0x9fu, zwidth);
    gq_w(0x16u, region | 15u << 10); gq_w(0xd5u, scissor | 15u << 10);
}

static void ww_vert(int transformed, uint32_t x, uint32_t y, float half)
{
    const float u = (float)(x - WW_X0) + half, v = (float)y + half, px = (float)x + half, py = (float)y + half;
    if (transformed) gq_vert(u / 512.0f, v / 8.0f, 0xffffffffu, px / 512.0f - 1.0f, py / 8.0f - 1.0f, 0);
    else gq_vert(u, v, 0xffffffffu, px, py, 0);
}

static void ww_strips(uint32_t psm, uint32_t x0, uint32_t x1)
{
    const uint32_t first = s_gq_v;
    for (uint32_t x = x0; x < x1; x += 16u) {
        for (uint32_t y = 1; y < 5u; y++) {
            const uint32_t n = y << 9 | ((x - WW_X0) & 511u), c = ww_colour(psm, n);
            gq_vert(0, 0, c, (float)x, (float)y, (float)n);
            gq_vert(0, 0, c, (float)(x + 16u), (float)(y + 1u), (float)n);
        }
    }
    gq_prim(6u, first);
}

static void ww_add(uint32_t shape, uint32_t psm, uint32_t x0, uint32_t x1)
{
    const int transformed = shape == WW_TTRI;
    gq_w(0x1eu, shape != WW_FLAT && shape < WW_CLEAR);
    if (shape >= WW_CLEAR) gq_w(0xd3u, 0x301u);
    if (shape == WW_STRIPS) {
        ww_strips(psm, x0, x1);
    } else if (shape == WW_TRI || transformed) {
        if (transformed) {
            gq_transform(0);
            gq_wf(0x42u, 512.0f); gq_wf(0x43u, 8.0f);
            gq_w(0x4cu, (2048u - 512u) << 4); gq_w(0x4du, (2048u - 8u) << 4);
        }
        ww_vert(transformed, x0, 1, 0); ww_vert(transformed, x1, 1, 0); ww_vert(transformed, x0, 5, 0);
        ww_vert(transformed, x1, 1, 0); ww_vert(transformed, x1, 5, 0); ww_vert(transformed, x0, 5, 0);
        gq_prim(3u, 0u);
    } else if (shape == WW_LINE) {
        for (uint32_t y = 1; y < 5u; y++) {
            gq_vert((float)(x0 - WW_X0), (float)y + 0.5f, 0xffffffffu, (float)x0, (float)y + 0.5f, 0);
            gq_vert((float)(x1 - WW_X0), (float)y + 0.5f, 0xffffffffu, (float)x1, (float)y + 0.5f, 0);
        }
        gq_prim(1u, 0u);
    } else if (shape == WW_POINTS) {
        for (uint32_t y = 1; y < 5u; y++) {
            for (uint32_t x = x0; x < x1; x++) ww_vert(0, x, y, 0.5f);
        }
        gq_prim(0u, 0u);
    } else {
        ww_vert(0, x0, 1, 0); ww_vert(0, x1, 5, 0);
        gq_prim(6u, 0u);
    }
    gq_w(0xd3u, 0u);
}

/* One shape; s_ww_name has the cell's name. Returns the pixels drawn if all are in their places. */
static uint32_t ww_draw(uint32_t width, uint32_t psm, uint32_t shape, uint32_t x0, uint32_t x1, uint32_t region, uint32_t scissor)
{
    if (!ww_ready()) return WW_NONE;
    ww_begin(psm, width, width, region, scissor);
    ww_add(shape, psm, x0, x1);
    if (!ww_submit(1)) return WW_NONE;
    const uint32_t names = shape == WW_STRIPS ? WW_STRIP : shape == WW_FLAT || shape == WW_CLEAR ? WW_ONE : WW_TEXEL;
    return ww_report("", GQ_VRAM(WW_P), psm, WW_EMPTY, names, width, 0u, ww_elsewhere(WW_P, WW_P));
}

static int ww_draws(void)
{
    static const uint16_t ends[8][2] = {
        {1023, 1023}, {511, 511}, {512, 512}, {767, 767}, {1022, 1022}, {1023, 511}, {511, 1023}, {600, 900},
    };
    static const uint16_t widths[6] = {512, 768, 1000, 1032, 1536, 2040};
    for (uint32_t k = 0; k < 128u; k++) {
        const uint32_t psm = k & 64u ? 0u : 3u, shape = k >> 3 & 7u, r = ends[k & 7u][0], s = ends[k & 7u][1];
        WW_NAME("w1024-%s-%s-%u-%u", ww_format[psm], ww_shape[shape], (unsigned int)r, (unsigned int)s);
        if (ww_draw(1024u, psm, shape, WW_X0, WW_X1, r, s) == WW_NONE) return 0;
    }
    for (uint32_t k = 0; k < 192u; k++) {
        const uint32_t width = widths[k >> 5], psm = k & 16u ? 0u : 3u, shape = k >> 1 & 7u, e = k & 1u ? 767u : 1023u;
        WW_NAME("w%u-%s-%s-%u", (unsigned int)width, ww_format[psm], ww_shape[shape], (unsigned int)e);
        if (ww_draw(width, psm, shape, WW_X0, WW_X1, e, e) == WW_NONE) return 0;
    }
    for (uint32_t k = 0; k < 12u; k++) {
        static const uint8_t some[3] = {WW_SPRITE, WW_CLEAR, WW_STRIPS};
        const uint32_t width = k >= 6u ? 1024u : 512u, psm = 1u + k / 3u % 2u, shape = some[k % 3u];
        WW_NAME("w%u-%s-%s-1023", (unsigned int)width, ww_format[psm], ww_shape[shape]);
        if (ww_draw(width, psm, shape, WW_X0, WW_X1, 1023u, 1023u) == WW_NONE) return 0;
    }
    for (uint32_t k = 0; k < 32u; k++) {
        const uint32_t width = k & 16u ? 768u : 512u, psm = k & 8u ? 0u : 3u, shape = k & 7u;
        WW_NAME("past-%u-%s-%s", (unsigned int)width, ww_format[psm], ww_shape[shape]);
        if (ww_draw(width, psm, shape, 880u, 912u, 1023u, 1023u) == WW_NONE) return 0;
    }
    return 1;
}

static uintptr_t ww_depth(uint32_t psm)
{
    return GQ_VRAM(WW_Z + (psm == 3u ? 0x600000u : 0x200000u));     /* row by row in this view (PSP-GE-DEPTHMAP-001) */
}

static int ww_depth_writes(void)
{
    for (uint32_t k = 0; k < 36u; k++) {
        const uint32_t width = ww_widths[k >> 2][0], zwidth = ww_widths[k >> 2][1], psm = k & 2u ? 0u : 3u, clear = k & 1u;
        if (!ww_ready()) return 0;
        WW_NAME("z%c-%s-%u-%u", clear ? 'c' : 'w', ww_format[psm], (unsigned int)width, (unsigned int)zwidth);
        ww_begin(psm, width, zwidth, 1023u, 1023u);
        gq_w(0x1eu, 0u); gq_w(0xe7u, 0u);
        if (clear) gq_w(0xd3u, 0x401u);
        else { gq_w(0x23u, 1u); gq_w(0xdeu, 1u); }
        ww_strips(psm, WW_X0, WW_X1);
        gq_w(0xd3u, 0u);
        if (!ww_submit(1)) return 0;
        const uint32_t elsewhere = ww_elsewhere(WW_P, WW_Z);
        (void)ww_report("", GQ_VRAM(WW_P), psm, WW_EMPTY, WW_STRIP, width, 0u, elsewhere);
        (void)ww_report("-z", ww_depth(psm), 0u, WW_EMPTY, WW_STRIP, zwidth, 0u, elsewhere);
    }
    return 1;
}

/* Which depth value each pixel's test reads, bit by bit. */
static int ww_depth_test(uint32_t psm, uint32_t width, uint32_t zwidth, uint32_t half)
{
    static uint16_t read[4][504];
    static uint8_t drawn[4][504];
    static char name[64];
    const uint32_t x0 = half ? 520u : WW_X0;
    const uintptr_t z = ww_depth(psm), fb = GQ_VRAM(WW_P);
    uint32_t out[8] = {0};
    memset(read, 0xff, sizeof(read)); memset(drawn, 0, sizeof(drawn));
    WW_NAME("zt-%s-%u-%u-%c", ww_format[psm], (unsigned int)width, (unsigned int)zwidth, half ? 'b' : 'a');
    for (uint32_t pass = 0; pass < 17u; pass++) {
        if (!ww_ready()) return 0;
        for (uint32_t i = 0; i < 32768u; i++) ww_put(z, 0u, i, pass == 15u ? 0u : pass == 16u || (i >> pass & 1u) ? 0xffffu : 0u);
        ww_begin(psm, width, zwidth, 1023u, 1023u);
        gq_w(0x23u, 1u); gq_w(0xdeu, 7u); gq_w(0xe7u, 1u);
        gq_vert((float)(x0 - WW_X0), 1, 0xffffffffu, (float)x0, 1, 16384);
        gq_vert((float)(x0 - WW_X0 + 504u), 5, 0xffffffffu, (float)(x0 + 504u), 5, 16384);
        gq_prim(6u, 0u);
        if (!ww_submit(pass == 0u)) return 0;
        for (uint32_t i = 0; i < WW_ZONE / (psm == 3u ? 4u : 2u); i++) {
            const uint32_t v = ww_get(fb, psm, i), row = (v >> 9 & 7u) - 1u, x = (WW_X0 + (v & 511u) - x0) & 511u;
            if (v == ww_held(WW_EMPTY, psm, i)) continue;
            ww_put(fb, psm, i, WW_BG);
            if (row > 3u || x >= 504u) out[7]++;
            else if (pass < 15u) read[row][x] &= (uint16_t)~(1u << pass);
            else if (pass == 15u) { out[0]++; drawn[row][x] = 1u; }
            else out[1]++;
        }
    }
    ww_fill(GQ_VRAM(WW_Z), WW_ZONE, WW_EMPTY, 3u);
    out[2] = 2166136261u;
    for (uint32_t k = 0; k < 4u * 504u; k++) {
        const uint32_t row = k / 504u, x = k % 504u, at = read[row][x] & 0x7fffu;
        if (!drawn[row][x]) continue;
        out[2] = (out[2] ^ at) * 16777619u;
        if (at == (row + 1u) * zwidth + x0 + x) out[3]++;
        else if (out[4]++ == 0u) { out[5] = (x0 + x) | (row + 1u) << 16; out[6] = at; }
    }
    for (uint32_t k = 0; k < 64u; k++) {
        const uint32_t x = ww_cols[k & 15u] - x0;
        s_gq_row[k] = x < 504u && drawn[k >> 4][x] ? read[k >> 4][x] & 0x7fffu : WW_NONE;
    }
    hle_record(s_ww_name, gq_status(), 0, out, 8);
    snprintf(name, sizeof(name), "%s-px", s_ww_name);
    hle_record(name, "PASS", 0, s_gq_row, 64);
    return 1;
}

static int ww_reads(void)
{
    for (uint32_t k = 0; k < 36u; k++) {
        if (!ww_depth_test(k & 2u ? 0u : 3u, ww_widths[k >> 2][0], ww_widths[k >> 2][1], k & 1u)) return 0;
    }
    for (uint32_t k = 0; k < 28u; k++) {
        const uint32_t width = ww_widths[k >> 2][0], psm = k & 2u ? 0u : 3u, x0 = k & 1u ? 520u : WW_X0;
        if (!ww_ready()) return 0;
        WW_NAME("bl-%s-%u-%c", ww_format[psm], (unsigned int)width, k & 1u ? 'b' : 'a');
        ww_fill(GQ_VRAM(WW_P), WW_ZONE, WW_NUMBER11, psm);
        ww_begin(psm, width, width, 1023u, 1023u);
        gq_w(0x1eu, 0u); gq_w(0x21u, 1u); gq_w(0xdfu, 0xaau); gq_w(0xe0u, 0xffffffu); gq_w(0xe1u, 0xffffffu);
        gq_vert(0, 0, 0xff400000u, (float)x0, 1, 0);
        gq_vert(0, 0, 0xff400000u, (float)(x0 + 504u), 5, 0);
        gq_prim(6u, 0u);
        if (!ww_submit(1)) return 0;
        (void)ww_report("", GQ_VRAM(WW_P), psm, WW_NUMBER11, WW_ADD, width, 0u, ww_elsewhere(WW_P, WW_P));
    }
    for (uint32_t k = 0; k < 28u; k++) {
        const uint32_t width = ww_widths[k >> 2][0], psm = k & 2u ? 0u : 3u, add = k & 1u ? 512u : 0u;
        const uint32_t from = 0x04000000u + WW_P + add * (psm == 3u ? 4u : 2u);
        if (!ww_ready()) return 0;
        WW_NAME("tx-%s-%u-%s", ww_format[psm], (unsigned int)width, add ? "hi" : "lo");
        ww_fill(GQ_VRAM(WW_P), WW_ZONE, WW_NUMBER, psm);
        ww_begin(psm, 512u, 512u, 511u, 511u);
        gq_w(0x9cu, WW_SMALL);
        gq_w(0xa0u, from); gq_w(0xa8u, (from >> 8 & 0x000f0000u) | width); gq_w(0xcbu, 0u);
        gq_vert(0, 0, 0xffffffffu, 0, 0, 0);
        gq_vert(512, 4, 0xffffffffu, 512, 4, 0);
        gq_prim(6u, 0u);
        if (!ww_submit(1)) return 0;
        uint32_t changed = 0;           /* the numbers themselves must still be there */
        for (uint32_t i = 0; i < WW_ZONE / (psm == 3u ? 4u : 2u); i++) changed += ww_get(GQ_VRAM(WW_P), psm, i) != ww_held(WW_NUMBER, psm, i);
        ww_fill(GQ_VRAM(WW_P), WW_ZONE, WW_EMPTY, 3u);
        (void)ww_report("", GQ_VRAM(WW_SMALL), psm, WW_EMPTY, WW_READ, width, add, changed + ww_elsewhere(WW_SMALL, WW_SMALL));
    }
    return 1;
}

/* A block transfer of 16x3 pixels. `dst`: the destination has the stride and the position, and the source is the block; else the source has
 * them, and the destination is video memory. `vram`: the side with the stride is in video memory. */
static int ww_copy(uint32_t psm, uint32_t dst, uint32_t vram, uint32_t stride, uint32_t x)
{
    static uint32_t out[32];
    static char name[64];
    const uint32_t size = psm == 3u ? 4u : 2u, mark = psm == 3u ? 0x40000000u : 0x4000u, pixels = WW_HALF / size;
    const uint32_t from_vram = !dst && vram, to_vram = !dst || vram, block = GQ_PHYS(s_ww_block) + WW_GUARD;
    const uint32_t from = from_vram ? 0x04000000u + WW_P : block, to = to_vram ? 0x04000000u + WW_P + WW_HALF : block + WW_HALF;
    const uintptr_t source = from_vram ? GQ_VRAM(WW_P) : WW_RAM + WW_GUARD;
    const uintptr_t target = to_vram ? GQ_VRAM(WW_P + WW_HALF) : WW_RAM + WW_GUARD + WW_HALF;
    const uint32_t ss = dst ? 64u : stride, sx = dst ? 0u : x, ds = dst ? stride : 64u, dx = dst ? x : 0u;
    uint32_t last = WW_NONE - 1u, beside = 0;
    if (!ww_ready()) return 0;
    for (uint32_t i = 0; i < pixels; i++) ww_put(source, psm, i, mark | i);
    s_gq_n = 0; s_gq_v = 0;
    gq_w(0xb2u, from & 0xfffff0u); gq_w(0xb3u, (from >> 24) << 16 | ss);
    gq_w(0xb4u, to & 0xfffff0u); gq_w(0xb5u, (to >> 24) << 16 | ds);
    gq_w(0xebu, sx); gq_w(0xecu, dx); gq_w(0xeeu, 15u | 2u << 10);
    gq_w(0xeau, psm == 3u);
    if (!ww_submit(1)) return 0;
    for (uint32_t i = 0; i < pixels; i++) {
        beside += ww_get(source, psm, i) != (mark | i);
        ww_put(source, psm, i, WW_BG);
    }
    memset(out, 0, sizeof(out)); memset(s_gq_row, 0xff, sizeof(s_gq_row));
    out[2] = 2166136261u;
    for (uint32_t i = 0; i < pixels; i++) {
        const uint32_t v = ww_get(target, psm, i);
        uint32_t same = 0;
        if (v == ww_held(WW_EMPTY, psm, i)) continue;
        ww_put(target, psm, i, WW_BG);
        if (out[0] < 64u) s_gq_row[out[0]] = v;
        out[0]++;
        out[2] = (out[2] ^ i) * 16777619u;
        out[2] = (out[2] ^ v) * 16777619u;
        for (uint32_t y = 0; y < 3u; y++) {
            const uint32_t c = i - (y * ds + dx);
            same |= c < 16u && v == (mark | (y * ss + sx + c));
        }
        if (same) out[3]++;
        else if (out[4]++ == 0u) { out[5] = i; out[6] = v; }
        if (i != last + 1u && ++out[7] <= 12u) out[6u + 2u * out[7]] = i;
        if (out[7] <= 12u) out[7u + 2u * out[7]]++;
        last = i;
    }
    for (uint32_t i = 0; i < sizeof(s_ww_block) / 4u; i++) {    /* source and destination are background again */
        const uint32_t v = ww_get(WW_RAM, 3u, i);
        beside += v != WW_BG;
        ww_put(WW_RAM, 3u, i, WW_BG);
    }
    out[1] = beside + ww_elsewhere(WW_NO_ZONE, WW_NO_ZONE);
    hle_record(s_ww_name, gq_status(), 0, out, 32);
    snprintf(name, sizeof(name), "%s-px", s_ww_name);
    hle_record(name, "PASS", 0, s_gq_row, 64);
    if (beside != 0u) s_ww_why = WW_OUTSIDE;
    else if (out[0] == 0u && !to_vram) s_ww_why = WW_NOWHERE;
    return s_ww_why == 0u;
}

static int ww_copies(void)
{
    static const uint16_t strides[6] = {512, 1024, 1032, 1536, 2040, 0};
    for (uint32_t k = 0; k < 64u; k++) {
        const uint32_t at = k < 40u ? k : k < 56u ? k - 40u : k - 16u;      /* stride 0 after the positions */
        const uint32_t psm = at & 1u ? 3u : 0u, bits = psm ? 32u : 16u, dst = at >> 1 & 1u;
        if (k >= 40u && k < 56u) {
            const uint32_t x = at & 4u ? 1016u : 504u, stride = at & 8u ? 1536u : 1024u;
            WW_NAME("cx-%u-%s-%u-%u", (unsigned int)bits, dst ? "dst" : "src", (unsigned int)x, (unsigned int)stride);
            if (!ww_copy(psm, dst, 0u, stride, x)) return 0;
        } else {
            const uint32_t vram = !(at >> 2 & 1u), stride = strides[at >> 3];   /* video memory first, where nothing can be lost */
            WW_NAME("cp-%u-%s-%s-%u", (unsigned int)bits, dst ? "dst" : "src", vram ? "vram" : "ram", (unsigned int)stride);
            if (!ww_copy(psm, dst, vram, stride, 0u)) return 0;
        }
    }
    return 1;
}

static int ww_controls(void)
{
    uint32_t out[4];
    hle_step("must-fail");
    out[0] = (uint32_t)sceGeListSync(-1, 1);
    out[1] = (uint32_t)sceGeDrawSync(2);
    out[2] = (uint32_t)sceKernelGetCompiledSdkVersion();
    if (!ww_ready()) return 0;
    ww_begin(3u, 512u, 512u, 1023u, 1023u);
    WW_NAME("none");
    if (!ww_submit(1)) return 0;
    out[3] = ww_elsewhere(WW_NO_ZONE, WW_NO_ZONE);
    const int good = (out[0] & out[1]) >> 31 != 0u && out[3] == 0u;
    hle_record("must-fail", good ? "PASS" : "FAIL", 0, out, 4);
    if (!good) s_ww_why = WW_CONTROL;
    for (uint32_t psm = 0; psm < 4u && good; psm += 3u) {
        WW_NAME("ctl-%s", ww_format[psm]);
        const uint32_t n = ww_draw(512u, psm, WW_SPRITE, WW_X0, WW_X0 + 16u, 511u, 511u);
        if (n == WW_NONE) return 0;
        /* in a width of 512 the column 512 further on is the next row, so look at two places themselves */
        if (n != 64u || (s_gq_row[1] & 0xfffu) != 0x200u || (s_gq_row[17] & 0xfffu) != 0x400u) { s_ww_why = WW_CONTROL; return 0; }
    }
    return good;
}

static int ww_run(void)
{
    volatile uint32_t *const vram = (volatile uint32_t *)(uintptr_t)GQ_VRAM(0u);
    hle_step("vram-save");
    if (sceGeDrawSync(1) != PSP_GE_LIST_DONE || sceGeEdramGetSize() != sizeof(s_ww_save) ||
        (uint32_t)(uintptr_t)sceGeEdramGetAddr() != 0x04000000u) return 0;
    sceKernelDcacheWritebackInvalidateAll();
    for (uint32_t i = 0; i < WW_VRAM_WORDS; i++) { s_ww_save[i] = vram[i]; vram[i] = WW_BG; }
    ww_fill(WW_RAM, sizeof(s_ww_block), WW_EMPTY, 3u);
    const int go_on = ww_controls() && ww_draws() && ww_depth_writes() && ww_reads() && ww_copies();
    uint32_t back = WW_NONE;
    const int idle = !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
    if (s_ww_why != 0u) s_gq_stop = 0xfffffff0u + s_ww_why;
    if (!idle || s_ww_why == WW_HANG || s_ww_why == WW_NOWHERE || s_ww_why == WW_OUTSIDE) {
        hle_need_restart(HLE_STEP_LINE("restart-needed"));
    }
    if (idle) {                         /* or the GE may still draw: nothing is touched */
        hle_step("vram-restore");
        back = 0;
        for (uint32_t i = 0; i < WW_VRAM_WORDS; i++) vram[i] = s_ww_save[i];
        __asm__ volatile("sync" ::: "memory");
        for (uint32_t i = 0; i < WW_VRAM_WORDS; i++) back += vram[i] != s_ww_save[i];
    }
    hle_record("vram-restore", back == 0u ? "PASS" : "FAIL", 0, &back, 1);
    return go_on;
}
#endif /* GE_CASE_WIDE */

#if PSP_ORACLE_CASE == GE_CASE_TEXEL_EDGES || PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
/* ---- The pictures of ge-texel-edges (312, PSP-GE-EXACT-010, #6244) ----
 * A picture is 12x12 pixels of a 64x64 texture, twelve in a row, 16 pixels apart from (8, 8) on. In its number bit 0 is mirrored in
 * u, bit 1 mirrored in v, and bit 2 is 16 texels instead of 8. Pictures 0 to 15 are strips from texel (8, 8), with bit 3 from
 * (32, 32). Pictures 16 to 23, from (8, 8), are sprites; for the skewed kinds strips whose triangles meet along the other
 * diagonal. The case itself isn't in this tree: these are its corners, for the control of ge-sprite-texels. */
enum { TE_PLAIN, TE_SIZE, TE_MAG, TE_MIN, TE_MIP, TE_AUTO, TE_REGION, TE_X, TE_Y, TE_U, TE_V, TE_TURN, TE_SKEW_X, TE_SKEW_Y,
       TE_SKEW_U, TE_SKEW_V, TE_FLAT_U, TE_FLAT_V, TE_KINDS };
#define TE_PICTURES 24u

static uint32_t te_left(uint32_t picture) { return 8u + 16u * (picture % 12u); }
static uint32_t te_top(uint32_t picture) { return 8u + 16u * (picture / 12u); }

/* The corner of a picture on its right (r) and at its bottom (d). */
static void te_corner(uint32_t kind, uint32_t picture, uint32_t r, uint32_t d)
{
    const uint32_t texels = picture & 4u ? 16u : 8u, from = picture < 16u && (picture & 8u) != 0u ? 32u : 8u;
    const uint32_t col = (picture & 1u) ^ (kind == TE_TURN ? d : r);
    const uint32_t row = (picture >> 1 & 1u) ^ (kind == TE_TURN ? 1u - r : d);
    const uint32_t u = from + (kind == TE_FLAT_U ? 0u : texels * col) + (kind == TE_SKEW_U ? d : 0u);
    const uint32_t v = from + (kind == TE_FLAT_V ? 0u : texels * row) + (kind == TE_SKEW_V ? r : 0u);
    const uint32_t x = te_left(picture) + 12u * r + (kind == TE_SKEW_X ? d : 0u);
    const uint32_t y = te_top(picture) + 12u * d + (kind == TE_SKEW_Y ? r : 0u);
    gq_vert((float)u + (kind == TE_U ? 0.25f : 0.0f), (float)v + (kind == TE_V ? 0.25f : 0.0f), 0xffffffffu,
            (float)x + (kind == TE_X ? 0.25f : 0.0f), (float)y + (kind == TE_Y ? 0.25f : 0.0f), 0.0f);
}
#endif /* GE_CASE_TEXEL_EDGES or GE_CASE_SPRITE_TEXELS */

#if PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
/* ---- Texels of stretched sprites, slivers and triangles with a level top (PSP-GE-SPRITE-001, #6419, #6099, #6422, #6244) ----
 * Places where this project's two renderers differ, or where its rule is not measured. Every picture is 8888 and replaces what was there;
 * a row holds what the PSP drew. The groups come in the order of the issues, so that a stop at the time limit loses the least.
 *
 * Textures: `n`, 16x16, names its texels: red is 16 times the column, green 16 times the row, blue a fixed mix; it is the one that
 * #6419 used, with its level 1 of 8x8 (#6099's comment doesn't name its texture). `w`, 16x16, is black and white: red is 254 in odd columns, green 254 in odd rows. So
 * with a smooth filter a byte is (254 * k) >> 4 for the odd column's (or row's) weight of k sixteenths. 64x64: red is
 * the column, green the row. Before each list the picture is 0x00ffffff, and no texel or colour has a byte of 255: a byte 0xff, or a half word 0xffff,
 * means not drawn. All words that are not used are 0xffffffff.
 *
 * `must-fail`: sceGeListSync of the list -1 and sceGeDrawSync in mode 2, which must be refused; the SDK version the program declares (it
 * calls nothing to declare one); then pixels changed by a list without a primitive, by a sprite of width 0 and by one of 16x1.
 * `ctl-sweep-0-<n>`: the control, sweep-0-<n> of ge-exact-rest, word for word. `ctl-te-plain-<picture>-<half>`: the same of ge-texel-edges.
 *
 * #6419. s0: x 0.25 to 511.25, u 400 to 401.25. s1: the same, u 400.25 to 400. s2: x 0 to 511, u 510.5 to 511.4375, v 0.015625 to 1. s3: x 0 to 512,
 * u 255.24996948 to 511.24996948. Each is one row high, v 0 to 1 but for s2, and the texture repeats. In the issue s0 and s1 have the filter lm, s2 and
 * s3 have n.
 * `px-6419`: the whole pixels (153, 12) of s0, (0, 12) of s1, (272, 12) of s2 and (1, 12) of s3, to be compared with the issue's table.
 * `st-<form>-<s>-<filter>-<texture><half>`: 512 pixels in two records, four to a word, lowest byte first: red, or green for the turned forms, where v
 * runs along the row. Form: given; mirror, u from its other end; turn, drawn a quarter turned; tmir, both; strip, two triangles; order, the
 * other corner first. Filter: n nearest, l smooth (0x101), nm nearest with a mip level (0x004), lm smooth with one (0x107). Texture w only with l and lm.
 * `sh-<how>-<shift>-<s>-<texture><half>`: the same with the issue's own filter, and u moved: both ends (both), both ends and mirrored
 * (bmir), or the first end only (first), by sx_shift[shift], from -1/16 to 1/16.
 *
 * #6099. `px-6099`: the whole pixels (12, 13) of r0, (12, 13) of r1, (254, 12) of r2 and (58, 23) of r3, the comment's four rectangles. The
 * comment's own numbers are of another texture: compare the weights in the w records with the two renderers.
 * `re-<sprite><form>-<texture>-<n>`: red and green of each pixel, two pixels to a word, row by row, of the picture and one pixel round it, where
 * there is room (sx_rects names the window). Sprites r0 to r3, and eleven more that gpu-coherence-selftest compares between the renderers
 * only. Form, for r0 to r3: nothing, as given; u, v, uv, mirrored; s, two triangles.
 *
 * #6422. `cu-issue-<thru|w1>-<cull>`: the issue's triangle (257, 12.5), (256, 12.55), (250, 12.5625), culling off (off) or on with
 * mode 0 or 1. Two words each: its 16x4 pixels from (248, 10) on, a bit each, lowest first. Triangle 6 m + o is mirrored as m says (bit 0: x to 512 - x,
 * bit 1: y to 25 - y) and sends its corners in the order o; triangle t stands 4 t rows lower, and the cull mode moves it 16 pixels to the right.
 * `cs-<x|y>-<list|strip|w1>-<o|r>-<cull>`: slivers 180 pixels long, with their middle corner at 24 places from a sixteenth before to 15/128 behind a
 * pixel's centre line, in steps of 1/128. The long edge passes that corner's column 1/64 (words 0 to 23) or 3/64 (24 to 47) behind the line. So the place where the
 * PSP changes its mind tells whether it culls by the corners as given, cut to sixteenths or rounded to the nearest. x or y: the long axis; strip: as the
 * second triangle of a strip; w1: transformed; r: the two last corners exchanged. Word: first pixel, last << 10, how many << 20.
 *
 * Sixteenth edges. `ed-<x|y>-<thru|w1>-<kind>-<f>`: sprites from 2 + f/16 to 14 + g/16, 1 pixel wide on the other axis, with 12, 8, 16 or 24 texels from
 * texel 8 on (m: mirrored). Words 4 g to 4 g + 3: the texel of the 16 pixels from 0 on. strip12 and strip8: the same as two triangles.
 * `es-<kind>-<texture>-<f>`: the smooth filter, along x, with the two 16x16 textures, which repeat.
 *
 * A level top. `lt-<thru|w1>-<shift>-<m>`: a triangle (0, 0), (12, 0), (sx_low[shift], 12), to which 8 texels (m below 4) or 16 belong across and down, from
 * texel 8 on, mirrored in u (bit 0) and v (bit 1). Words 0 to 5: for each of the 12 rows a byte with the first pixel's place (from 26 left of the corner on)
 * and one with the number of pixels. Then the pixels, two to a word, row by row, red and green. `lo-<shift>`: word 6 m' + o, a checksum of the same triangle
 * with its corners in the order o (m' is m / 2, unmirrored in u).
 * `lc-<shift>-<n>`: smooth colours on a triangle (0, 0), (64, 0), (sx_far[shift], 48), whole pixels row by row; `lc-<shift>-rows`: two rows to a word, as above, from
 * 100 left of the corner on.
 *
 * `<group>-sum`: lists; lists that did not end well; pixels drawn; pixels drawn outside what the group's records show; a checksum of each place and pixel.
 * `again-st`: the same five words for the group st drawn once more at the end, and how many of them differ.
 *
 * No word may differ between two boots: no time, no address and no list number is recorded.
 *
 * VRAM 0x100000 to 0x17ffff is saved, used and put back; `vram-restore`: words that are not back. After a list that doesn't end nothing more is
 * drawn, `skipped` says 0xfffffff5, and the program refuses to unload. 0xfffffff3: a control failed. */
#define SX_WORDS 131072u                /* 512 pixels x 256 rows */
#define SX_MARK 0x00ffffffu
#define SX_NONE 0xffffffffu
#define SX_N 4096u                      /* where the textures n and w start in s_gq.tex; a level 1 is 256 words further */
#define SX_W 4416u

enum { SX_LINEAR = 1u, SX_MIP = 2u };
enum { SX_GIVEN, SX_MIRROR, SX_TURN, SX_TMIR, SX_STRIP, SX_ORDER };

struct sx_sprite { float u0, v0, x0, y0, u1, v1, x1, y1; };
static const struct sx_sprite sx_four[4] = {
    {400.0f, 0.0f, 0.25f, 12.0f, 401.25f, 1.0f, 511.25f, 13.0f}, {400.25f, 0.0f, 0.25f, 12.0f, 400.0f, 1.0f, 511.25f, 13.0f},
    {510.5f, 0.015625f, 0.0f, 12.0f, 511.4375f, 1.0f, 511.0f, 13.0f},
    {255.24996948f, 0.0f, 0.0f, 12.0f, 511.24996948f, 1.0f, 512.0f, 13.0f},
};
static const uint8_t sx_own[4] = {SX_LINEAR | SX_MIP, SX_LINEAR | SX_MIP, 0u, 0u};
static const char sx_filter_name[4][3] = {"n", "l", "nm", "lm"};
static const char sx_form[6][7] = {"given", "mirror", "turn", "tmir", "strip", "order"};
static const float sx_shift[16] = {
    -0.0625f, -0.03125f, -0.015625f, -0.0078125f, -0.00390625f, -0.001953125f, -0.000244140625f, -0.000030517578125f,
    0.000030517578125f, 0.000244140625f, 0.001953125f, 0.00390625f, 0.0078125f, 0.015625f, 0.03125f, 0.0625f,
};
struct sx_rect { char name[4]; uint8_t linear, mip, repeat; uint16_t x, y, w, h; struct sx_sprite s; };
static const struct sx_rect sx_rects[15] = {
    {"r0", 1, 0, 0, 9, 11, 32, 32, {0, 0, 10, 12, 20, 20, 40, 42}}, {"r1", 1, 0, 0, 9, 11, 32, 32, {0, 20, 40, 12, 20, 0, 10, 42}},
    {"r2", 1, 1, 0, 234, 11, 32, 32, {20, 0, 235, 12, 0, 20, 265, 42}}, {"r3", 1, 0, 0, 54, 11, 16, 16, {12, 0, 55, 12.25f, 0, 12, 69, 26.25f}},
    {"qu", 1, 0, 0, 0, 11, 16, 16, {16, 0, 0.25f, 12, 8, 8, 12.25f, 24}}, {"qt", 1, 0, 0, 0, 11, 16, 16, {0, 8, 12.25f, 12, 8, 16, 0.25f, 24}},
    {"ds", 1, 0, 0, 0, 11, 8, 8, {9.015625f, 0, 0, 12, 0.984375f, 5, 5, 17}}, {"ha", 0, 0, 1, 0, 11, 16, 16, {0, 0, 0, 12.5f, 8, 8, 12, 24.5f}},
    {"rv", 1, 0, 0, 9, 11, 32, 32, {0, 20, 10, 12, 20, 0, 40, 42}}, {"hi", 1, 0, 1, 0, 12, 512, 1, {4096, 0, 0, 12, 4097, 1, 511, 13}},
    {"st", 1, 0, 0, 0, 12, 512, 1, {8, 0, 0, 12, 9, 1, 511, 13}}, {"re", 1, 0, 0, 0, 12, 512, 1, {9, 0, 0, 12, 8, 1, 511, 13}},
    {"wi", 0, 0, 1, 0, 12, 512, 1, {255.25f, 0, 0, 12, 511.25f, 1, 512, 13}}, {"wt", 0, 0, 1, 0, 12, 512, 1, {0, 511.25f, 512, 12, 1, 255.25f, 0, 13}},
    {"th", 0, 0, 1, 0, 12, 512, 1, {510.5f, 0, 0, 12, 511.5f, 1, 511, 13}},
};
static const uint8_t sx_order[6][3] = {{0, 1, 2}, {1, 2, 0}, {2, 0, 1}, {0, 2, 1}, {2, 1, 0}, {1, 0, 2}};
static const int8_t sx_low[12] = {-1, -3, -6, -11, -12, -13, -20, -26, 0, 5, 15, 24};
static const int8_t sx_far[8] = {-1, -16, -40, -64, -100, 0, 32, 80};

static uint32_t s_sx_save[SX_WORDS], s_sx_px[SX_WORDS];
static uint32_t s_sx_sum[5], s_sx_shown, s_sx_why;
static int s_sx_quiet;
static char s_sx_name[40];

#define SX_NAME(...) snprintf(s_sx_name, sizeof(s_sx_name), __VA_ARGS__)

static int sx_drawn(uint32_t x, uint32_t y)
{
    return (s_sx_px[y * 512u + x] & 0x00ffffffu) != SX_MARK;
}

/* Changes the filter of a list that has begun. Textures: 0 the 64x64 one, 1 n, 2 w; only 1 and 2 have a level 1. */
static void sx_filter(uint32_t texture, uint32_t filter)
{
    const uint32_t low = GQ_PHYS(&s_gq.tex[(texture == 1u ? SX_N : SX_W) + 256u]), mip = filter & SX_MIP;
    gq_w(0xc6u, (filter & SX_LINEAR ? 0x101u : 0u) | (!mip ? 0u : filter & SX_LINEAR ? 6u : 4u));
    gq_w(0xa1u, low); gq_w(0xa9u, (low >> 8 & 0x000f0000u) | 8u); gq_w(0xb9u, 0x0303u);
    gq_w(0xc2u, mip ? 1u << 16 : 0u);
    gq_w(0xcbu, 0u);
}

static void sx_state(uint32_t texture, uint32_t filter, int repeat, int transformed)
{
    static const uint32_t full = 511u | 255u << 10;
    const uint32_t at = texture == 0u ? 0u : texture == 1u ? SX_N : SX_W;
    const uint32_t tex = GQ_PHYS(&s_gq.tex[at]), size = texture == 0u ? 64u : 16u;
    gq_begin(3u, 3u, size, 6u, 0u, 11u, 0u);
    gq_w(0x16u, full); gq_w(0xd5u, full);
    gq_w(0xa0u, tex); gq_w(0xa8u, (tex >> 8 & 0x000f0000u) | size); gq_w(0xb8u, texture == 0u ? 0x0606u : 0x0404u);
    if (repeat) gq_w(0xc7u, 0u);
    sx_filter(texture, filter);
    if (transformed) gq_transform(0);
}

static void sx_vert(int transformed, float u, float v, uint32_t colour, float x, float y)
{
    if (transformed) gq_vert(u / 64.0f, v / 64.0f, colour, x / 128.0f - 1.0f, y / 128.0f - 1.0f, 0.0f);
    else gq_vert(u, v, colour, x, y, 0.0f);
}

/* One sprite, or as two triangles; the strip's corners get what the sprite, turned or not, has there. */
static void sx_put(int transformed, const struct sx_sprite *s, int strip)
{
    const uint32_t first = s_gq_v;
    const int turned = (s->x0 > s->x1) != (s->y0 > s->y1);
    if (!strip) {
        sx_vert(transformed, s->u0, s->v0, 0xffffffffu, s->x0, s->y0);
        sx_vert(transformed, s->u1, s->v1, 0xffffffffu, s->x1, s->y1);
    }
    for (uint32_t i = 0; strip && i < 4u; i++) {
        const int right = (i & 1u) != 0u, down = i > 1u;
        sx_vert(transformed, (turned ? down : right) ? s->u1 : s->u0, (turned ? right : down) ? s->v1 : s->v0, 0xffffffffu,
                right ? s->x1 : s->x0, down ? s->y1 : s->y0);
    }
    gq_prim(strip ? 4u : 6u, first);
}

static int sx_ready(void)
{
    return !gq_late() && !s_hle_stop_requested && !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
}

/* Runs the list, takes the picture into s_sx_px and makes it empty again. 0: nothing more may be drawn. */
static int sx_submit(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    __asm__ volatile("sync" ::: "memory");
    const int ok = gq_submit(NULL) && !s_gq_pending && s_gq_out[4] <= GQ_WAIT_FREED;
    s_sx_sum[0]++;
    s_sx_sum[1] += !ok;
    if (s_gq_out[4] == GQ_WAIT_DEADLINE || s_gq_pending) s_sx_why = 5u;
    if (!ok) return 0;
    for (uint32_t i = 0; i < SX_WORDS; i++) {
        const uint32_t v = s_sx_px[i] = fb[i];
        if (v == SX_MARK) continue;
        fb[i] = SX_MARK;
        s_sx_sum[2]++;
        s_sx_sum[4] = ((s_sx_sum[4] ^ i) * 16777619u ^ v) * 16777619u;
    }
    __asm__ volatile("sync" ::: "memory");
    return 1;
}

static void sx_open(const char *group)
{
    hle_step(group);
    memset(s_sx_sum, 0, sizeof(s_sx_sum));
    s_sx_sum[4] = 2166136261u;
    s_sx_shown = 0;
}

static int sx_close(const char *group, int ok)
{
    s_sx_sum[3] = s_sx_sum[2] - s_sx_shown;
    SX_NAME("%s-sum", group);
    if (!s_sx_quiet) hle_record(s_sx_name, ok ? "PASS" : "FAIL", 0, s_sx_sum, 5);
    return ok;
}

static void sx_write(uint32_t count)
{
    if (!s_sx_quiet) hle_record(s_sx_name, gq_status(), 0, s_gq_row, count);
    memset(s_gq_row, 0xff, sizeof(s_gq_row));
}

/* Row y's 512 pixels, one byte of each, as two records */
static void sx_row(const char *name, char texture, uint32_t y, uint32_t shift)
{
    for (uint32_t half = 0; half < 2u; half++) {
        memset(s_gq_row, 0, sizeof(s_gq_row));
        for (uint32_t i = 0; i < 256u; i++) {
            const uint32_t x = half * 256u + i;
            s_gq_row[i / 4u] |= (s_sx_px[y * 512u + x] >> shift & 255u) << (8u * (i % 4u));
            s_sx_shown += (uint32_t)sx_drawn(x, y);
        }
        SX_NAME("%s-%c%u", name, texture, (unsigned int)half);
        sx_write(64u);
    }
}

/* ---- Controls ---- */
static int sx_controls(void)
{
    uint32_t out[6];
    sx_open("must-fail");
    out[0] = (uint32_t)sceGeListSync(-1, 1);
    out[1] = (uint32_t)sceGeDrawSync(2);
    out[2] = (uint32_t)sceKernelGetCompiledSdkVersion();
    for (uint32_t k = 0; k < 3u; k++) {
        const struct sx_sprite s = {0, 0, 8, 8, 16, 1, k == 1u ? 8.0f : 24.0f, 9};
        if (!sx_ready()) return 0;
        sx_state(1u, 0u, 0, 0);
        if (k != 0u) sx_put(0, &s, 0);
        s_sx_sum[2] = 0;
        if (!sx_submit()) return 0;
        out[3u + k] = s_sx_sum[2];
    }
    const int good = (out[0] & out[1]) >> 31 != 0u && out[3] == 0u && out[5] == 16u;
    hle_record("must-fail", good ? "PASS" : "FAIL", 0, out, 6);
    if (!good) { s_sx_why = 3u; return 0; }

    /* gq_run_filter's first raw cell: u from 0.5 to 1.5 over 256 pixels, as a sprite, a strip, and both backwards. Its texture has 256 rows, and
     * v 6.5 reads the sixth and the seventh. */
    sx_open("ctl-sweep-0");
    for (uint32_t i = 0; i < 4096u; i++) {
        const uint32_t x = i % 512u, y = i / 512u;
        s_gq.tex[i] = gq_rgba(x & 1u ? 255u : 0u, x, y & 1u ? 255u : y >> 1, 255u);
    }
    if (!sx_ready()) return 0;
    gq_begin(3u, 3u, 512u, 9u, 0x101u, 11u, 0u);
    for (uint32_t r = 0; r < 4u; r++) {
        const float y = (float)r, a = r < 2u ? 0.5f : 1.5f, b = r < 2u ? 1.5f : 0.5f;
        const struct sx_sprite s = {a, 6.5f, 0, y, b, 6.5f, 256, y + 1.0f};
        sx_put(0, &s, (r & 1u) != 0u);
    }
    if (!sx_submit()) return 0;
    for (uint32_t n = 0; n < 16u; n++) {
        for (uint32_t i = 0; i < 64u; i++) s_gq_row[i] = s_sx_px[n / 4u * 512u + n % 4u * 64u + i];
        SX_NAME("ctl-sweep-0-%u", (unsigned int)n);
        sx_write(64u);
    }

    sx_open("ctl-te-plain");
    for (uint32_t i = 0; i < 4096u; i++) s_gq.tex[i] = gq_rgba(i % 64u, i / 64u, 255u, 255u);
    if (!sx_ready()) return 0;
    sx_state(0u, 0u, 0, 0);
    for (uint32_t p = 0; p < TE_PICTURES; p++) {
        const uint32_t first = s_gq_v, strip = p < 16u;
        for (uint32_t i = 0; i < (strip ? 4u : 2u); i++) te_corner(TE_PLAIN, p, strip ? i & 1u : i, strip ? i >> 1 : i);
        gq_prim(strip ? 4u : 6u, first);
    }
    if (!sx_submit()) return 0;
    for (uint32_t n = 0; n < 2u * TE_PICTURES; n++) {
        const uint32_t left = te_left(n / 2u) - 2u, top = te_top(n / 2u) - 2u + 8u * (n & 1u);
        for (uint32_t i = 0; i < 64u; i++) {        /* that case's empty pixels are 0 */
            s_gq_row[i] = 0;
            for (uint32_t k = 0; k < 2u; k++) {
                const uint32_t x = left + 2u * (i % 8u) + k, y = top + i / 8u;
                if (sx_drawn(x, y)) s_gq_row[i] |= (s_sx_px[y * 512u + x] & 0xffffu) << (16u * k);
            }
        }
        SX_NAME("ctl-te-plain-%u-%u", (unsigned int)(n / 2u), (unsigned int)(n & 1u));
        sx_write(64u);
    }
    return 1;
}

/* ---- #6419 ---- */
/* Sprite s of sx_four in a form, with its row at y and its u moved. */
static struct sx_sprite sx_stretched(uint32_t s, uint32_t form, uint32_t y, float first, float last)
{
    struct sx_sprite p = sx_four[s];
    p.u0 += first; p.u1 += last;
    p.y0 = (float)y; p.y1 = (float)(y + 1u);
    if (form == SX_MIRROR || form == SX_TMIR) { const float u = p.u0; p.u0 = p.u1; p.u1 = u; }
    if (form == SX_TURN || form == SX_TMIR) {
        const struct sx_sprite t = {p.v0, p.u1, p.x1, p.y0, p.v1, p.u0, p.x0, p.y1};
        return t;
    }
    if (form == SX_ORDER) {
        const struct sx_sprite t = {p.u1, p.v1, p.x1, p.y1, p.u0, p.v0, p.x0, p.y0};
        return t;
    }
    return p;
}

/* The issue's own pixels: sprite by sprite, each in its own list and place. */
static int sx_whole_pixels(const char *name, const uint16_t (*at)[2], int rects)
{
    uint32_t out[4];
    hle_step(name);
    for (uint32_t k = 0; k < 4u; k++) {
        const struct sx_rect *const r = &sx_rects[k];
        if (!sx_ready()) return 0;
        if (rects) sx_state(1u, (r->linear ? SX_LINEAR : 0u) | (r->mip ? SX_MIP : 0u), r->repeat, 0);
        else sx_state(1u, sx_own[k], 1, 0);
        sx_put(0, rects ? &r->s : &sx_four[k], 0);
        if (!sx_submit()) return 0;
        out[k] = s_sx_px[at[k][1] * 512u + at[k][0]];
    }
    hle_record(name, gq_status(), 0, out, 4);
    return 1;
}

/* Form f of sprite s with a filter stands in row 12 + 16 f + 4 s + filter. */
static int sx_draw_st(void)
{
    for (uint32_t texture = 1; texture <= 2u; texture++) {
        if (!sx_ready()) return 0;
        sx_state(texture, 0u, 1, 0);
        for (uint32_t filter = 0; filter < 4u; filter++) {
            if (texture == 2u && !(filter & SX_LINEAR)) continue;
            sx_filter(texture, filter);
            for (uint32_t i = 0; i < 24u; i++) {
                const struct sx_sprite s = sx_stretched(i & 3u, i >> 2, 12u + 4u * i + filter, 0.0f, 0.0f);
                sx_put(0, &s, i >> 2 == SX_STRIP);
            }
        }
        if (!sx_submit()) return 0;
        for (uint32_t i = 0; i < 24u; i++) {
            const uint32_t form = i >> 2, turned = form == SX_TURN || form == SX_TMIR;
            for (uint32_t filter = 0; filter < 4u; filter++) {
                char name[28];
                if (texture == 2u && !(filter & SX_LINEAR)) continue;
                snprintf(name, sizeof(name), "st-%s-%u-%s", sx_form[form], (unsigned int)(i & 3u), sx_filter_name[filter]);
                sx_row(name, texture == 1u ? 'n' : 'w', 12u + 4u * i + filter, turned ? 8u : 0u);
            }
        }
    }
    return 1;
}

static int sx_group_st(void)
{
    sx_open("st");
    return sx_close("st", sx_draw_st());
}

/* How h and shift d of sprite s stand in row 12 + 64 h + 4 d + s. */
static int sx_draw_sh(void)
{
    static const char how[3][6] = {"both", "bmir", "first"};
    for (uint32_t texture = 1; texture <= 2u; texture++) {
        if (!sx_ready()) return 0;
        sx_state(texture, 0u, 1, 0);
        for (uint32_t s = 0; s < 4u; s++) {
            if (texture == 2u && !(sx_own[s] & SX_LINEAR)) continue;
            sx_filter(texture, sx_own[s]);
            for (uint32_t i = 0; i < 48u; i++) {
                const float shift = sx_shift[i & 15u];
                const struct sx_sprite p = sx_stretched(s, i >> 4 == 1u ? SX_MIRROR : SX_GIVEN, 12u + 4u * i + s, shift, i >> 4 == 2u ? 0.0f : shift);
                sx_put(0, &p, 0);
            }
        }
        if (!sx_submit()) return 0;
        for (uint32_t i = 0; i < 192u; i++) {
            char name[28];
            if (texture == 2u && !(sx_own[i & 3u] & SX_LINEAR)) continue;
            snprintf(name, sizeof(name), "sh-%s-%u-%u", how[i >> 6], (unsigned int)(i >> 2 & 15u), (unsigned int)(i & 3u));
            sx_row(name, texture == 1u ? 'n' : 'w', 12u + i, 0u);
        }
    }
    return 1;
}

static int sx_group_sh(void)
{
    sx_open("sh");
    return sx_close("sh", sx_draw_sh());
}

/* ---- #6099 ---- */
static int sx_draw_re(void)
{
    static const char form[5][3] = {"", "u", "v", "uv", "s"};
    for (uint32_t i = 0; i < 31u; i++) {        /* r0 to r3 in five forms, then the others as they are */
        const uint32_t f = i < 20u ? i % 5u : 0u;
        const struct sx_rect *const r = &sx_rects[i < 20u ? i / 5u : i - 16u];
        struct sx_sprite s = r->s;
        if (f == 1u || f == 3u) { s.u0 = r->s.u1; s.u1 = r->s.u0; }
        if (f == 2u || f == 3u) { s.v0 = r->s.v1; s.v1 = r->s.v0; }
        for (uint32_t texture = 1; texture <= (r->linear ? 2u : 1u); texture++) {
            const uint32_t pixels = (uint32_t)r->w * r->h;
            if (!sx_ready()) return 0;
            sx_state(texture, (r->linear ? SX_LINEAR : 0u) | (r->mip ? SX_MIP : 0u), r->repeat, 0);
            sx_put(0, &s, f == 4u);
            if (!sx_submit()) return 0;
            for (uint32_t n = 0; n * 128u < pixels; n++) {
                for (uint32_t k = 0; k < 64u; k++) {
                    for (uint32_t half = 0; half < 2u; half++) {
                        const uint32_t p = n * 128u + 2u * k + half, x = r->x + p % r->w, y = r->y + p / r->w;
                        if (p >= pixels) continue;
                        s_gq_row[k] = (s_gq_row[k] & ~(0xffffu << (16u * half))) | (s_sx_px[y * 512u + x] & 0xffffu) << (16u * half);
                        s_sx_shown += (uint32_t)sx_drawn(x, y);
                    }
                }
                SX_NAME("re-%s%s-%c-%u", r->name, form[f], texture == 1u ? 'n' : 'w', (unsigned int)n);
                sx_write(64u);
            }
        }
    }
    return 1;
}

static int sx_group_re(void)
{
    sx_open("re");
    return sx_close("re", sx_draw_re());
}

/* ---- #6422 ---- */
static const char sx_cull[3][4] = {"off", "0", "1"};

static void sx_flat(int transformed)
{
    sx_state(0u, 0u, 0, transformed);
    gq_w(0x1eu, 0u);
}

static void sx_cull_mode(uint32_t cull)
{
    gq_w(0x1du, cull != 0u);
    gq_w(0x9bu, cull == 2u);
}

static int sx_draw_cu(void)
{
    static const float corner[3][2] = {{257.0f, 12.5f}, {256.0f, 12.55f}, {250.0f, 12.5625f}};
    for (int w1 = 0; w1 < 2; w1++) {
        if (!sx_ready()) return 0;
        sx_flat(w1);
        for (uint32_t cull = 0; cull < 3u; cull++) {
            const uint32_t first = s_gq_v;
            sx_cull_mode(cull);
            for (uint32_t i = 0; i < 72u; i++) {
                const uint32_t t = i / 3u, mirror = t / 6u;
                const float *const c = corner[sx_order[t % 6u][i % 3u]];
                sx_vert(w1, 0, 0, 0xff332211u, (mirror & 1u ? 512.0f - c[0] : c[0]) + (float)(16u * cull),
                        (mirror & 2u ? 25.0f - c[1] : c[1]) + (float)(4u * t));
            }
            gq_prim(3u, first);
        }
        if (!sx_submit()) return 0;
        for (uint32_t cull = 0; cull < 3u; cull++) {
            for (uint32_t t = 0; t < 24u; t++) {
                s_gq_row[2u * t] = s_gq_row[2u * t + 1u] = 0;
                for (uint32_t i = 0; i < 64u; i++) {
                    const uint32_t on = (uint32_t)sx_drawn(248u + 16u * cull + i % 16u, 10u + 4u * t + i / 16u);
                    s_gq_row[2u * t + i / 32u] |= on << (i % 32u);
                    s_sx_shown += on;
                }
            }
            SX_NAME("cu-issue-%s-%s", w1 ? "w1" : "thru", sx_cull[cull]);
            sx_write(48u);
        }
    }
    return 1;
}

/* Sliver k of one list: its cull mode is k / 48, its long edge k / 24 % 2, its place k % 24; it lies in row, or column, 12 + k. */
static int sx_draw_cs(uint32_t which)
{
    static const char kind[3][6] = {"list", "strip", "w1"};
    const uint32_t down = which / 6u, how = which / 2u % 3u, back = which & 1u;
    if (!sx_ready()) return 0;
    sx_flat(how == 2u);
    for (uint32_t k = 0; k < 144u; k++) {
        const float centre = 12.5f + (float)k;
        const float at[3][2] = {{20.0f, centre - 0.1875f}, {k / 24u & 1u ? 132.5f : 117.5f, centre + (float)((int)(k % 24u) - 8) / 128.0f},
                                {200.0f, centre + 0.1875f}};
        const uint32_t first = s_gq_v;
        if (k % 48u == 0u) sx_cull_mode(k / 48u);
        for (uint32_t i = how == 1u ? 0u : 1u; i < 4u; i++) {       /* a strip starts with a triangle without an area */
            const uint32_t c = i == 0u ? 0u : back && i > 1u ? 4u - i : i - 1u;
            sx_vert(how == 2u, 0, 0, 0xff332211u, at[c][down], at[c][1u - down]);
        }
        gq_prim(how == 1u ? 4u : 3u, first);
    }
    if (!sx_submit()) return 0;
    for (uint32_t cull = 0; cull < 3u; cull++) {
        for (uint32_t k = 0; k < 48u; k++) {
            const uint32_t across = 12u + 48u * cull + k;
            uint32_t low = 0, high = 0, n = 0;
            for (uint32_t i = 0; i < 256u; i++) {
                if (!sx_drawn(down ? across : i, down ? i : across)) continue;
                if (n++ == 0u) low = i;
                high = i;
            }
            s_gq_row[k] = n == 0u ? SX_NONE : low | high << 10 | n << 20;
            s_sx_shown += n;
        }
        SX_NAME("cs-%c-%s-%c-%s", down ? 'y' : 'x', kind[how], back ? 'r' : 'o', sx_cull[cull]);
        sx_write(48u);
    }
    return 1;
}

static int sx_group_cull(void)
{
    int ok;
    sx_open("cu");
    if (!sx_close("cu", sx_draw_cu())) return 0;
    sx_open("cs");
    ok = 1;
    for (uint32_t which = 0; which < 12u && ok; which++) ok = sx_draw_cs(which);
    return sx_close("cs", ok);
}

/* ---- Edges on sixteenths ---- */
static const uint8_t sx_texels[4] = {12u, 8u, 16u, 24u};

/* 256 sprites in rows 16 band to 16 band + 15: f is i / 16, g is i % 16. Along x each has a row of 16 pixels, along y a column. */
static void sx_band(uint32_t band, uint32_t down, int transformed, uint32_t texels, int mirrored, int strip)
{
    const uint32_t first = s_gq_v;
    for (uint32_t i = 0; i < 256u; i++) {
        const float low = 2.0f + (float)(i >> 4) / 16.0f, high = 14.0f + (float)(i & 15u) / 16.0f, top = (float)(16u * band);
        const float a = mirrored ? (float)(8u + texels) : 8.0f, b = mirrored ? 8.0f : (float)(8u + texels);
        const float left = (float)(16u * (i & 15u)), row = top + (float)(i >> 4), column = (float)i;
        const struct sx_sprite x = {a, 5, left + low, row, b, 6, left + high, row + 1.0f}, y = {5, a, column, top + low, 6, b, column + 1.0f, top + high};
        const struct sx_sprite *const s = down ? &y : &x;
        if (strip) {
            sx_put(transformed, s, 1);
        } else {
            sx_vert(transformed, s->u0, s->v0, 0xffffffffu, s->x0, s->y0);
            sx_vert(transformed, s->u1, s->v1, 0xffffffffu, s->x1, s->y1);
        }
    }
    if (!strip) gq_prim(6u, first);
}

static void sx_band_records(const char *name, uint32_t band, uint32_t down)
{
    for (uint32_t f = 0; f < 16u; f++) {
        memset(s_gq_row, 0, sizeof(s_gq_row));
        for (uint32_t i = 0; i < 256u; i++) {
            const uint32_t x = down ? 16u * f + i / 16u : i, y = 16u * band + (down ? i % 16u : f);
            s_gq_row[i / 4u] |= (s_sx_px[y * 512u + x] >> (down ? 8u : 0u) & 255u) << (8u * (i % 4u));
            s_sx_shown += (uint32_t)sx_drawn(x, y);
        }
        SX_NAME("%s-%u", name, (unsigned int)f);
        sx_write(64u);
    }
}

static int sx_draw_ed(void)
{
    char name[28];
    for (uint32_t list = 0; list < 5u; list++) {
        const uint32_t down = list & 1u, bands = list == 4u ? 4u : 8u;
        const int w1 = list == 2u || list == 3u;
        if (!sx_ready()) return 0;
        sx_state(0u, 0u, 0, w1);
        for (uint32_t b = 0; b < bands; b++) {
            if (list == 4u) sx_band(b, b & 1u, 0, sx_texels[b >> 1], 0, 1);
            else sx_band(b, down, w1, sx_texels[b >> 1], (b & 1u) != 0u, 0);
        }
        if (!sx_submit()) return 0;
        for (uint32_t b = 0; b < bands; b++) {
            if (list == 4u) snprintf(name, sizeof(name), "ed-%c-thru-strip%u", "xy"[b & 1u], (unsigned int)sx_texels[b >> 1]);
            else snprintf(name, sizeof(name), "ed-%c-%s-%u%s", "xy"[down], w1 ? "w1" : "thru", (unsigned int)sx_texels[b >> 1], b & 1u ? "m" : "");
            sx_band_records(name, b, list == 4u ? b & 1u : down);
        }
    }
    return 1;
}

static int sx_draw_es(void)
{
    char name[28];
    for (uint32_t texture = 1; texture <= 2u; texture++) {
        if (!sx_ready()) return 0;
        sx_state(texture, SX_LINEAR, 1, 0);
        for (uint32_t b = 0; b < 4u; b++) sx_band(b, 0u, 0, sx_texels[b >> 1], (b & 1u) != 0u, 0);
        if (!sx_submit()) return 0;
        for (uint32_t b = 0; b < 4u; b++) {
            snprintf(name, sizeof(name), "es-%u%s-%c", (unsigned int)sx_texels[b >> 1], b & 1u ? "m" : "", texture == 1u ? 'n' : 'w');
            sx_band_records(name, b, 0u);
        }
    }
    return 1;
}

static int sx_group_edges(void)
{
    sx_open("ed");
    if (!sx_close("ed", sx_draw_ed())) return 0;
    sx_open("es");
    return sx_close("es", sx_draw_es());
}

/* ---- A level top ---- */
/* Where triangle i's upper left corner stands. i is 8 shift + m. */
static uint32_t sx_top_x(uint32_t i) { return 40u * (i % 6u) + (sx_low[i >> 3] < 0 ? 27u : 1u); }
static uint32_t sx_top_y(uint32_t i) { return 16u * (i / 6u) + 2u; }

static int sx_draw_tops(int transformed, uint32_t order)
{
    if (!sx_ready()) return 0;
    sx_state(0u, 0u, 0, transformed);
    for (uint32_t i = 0; i < 96u; i++) {
        const uint32_t texels = i & 4u ? 16u : 8u;
        for (uint32_t k = 0; k < 3u; k++) {
            const uint32_t c = sx_order[order][k], right = c == 1u, bottom = c == 2u;
            sx_vert(transformed, (float)(8u + texels * (right ^ (i & 1u))), (float)(8u + texels * (bottom ^ (i >> 1 & 1u))), 0xffffffffu,
                    (float)((int)sx_top_x(i) + (right ? 12 : bottom ? sx_low[i >> 3] : 0)), (float)(sx_top_y(i) + 12u * bottom));
        }
    }
    gq_prim(3u, 0u);
    return sx_submit();
}

static int sx_draw_lt(void)
{
    for (uint32_t pass = 0; pass < 2u; pass++) {
        if (!sx_draw_tops(pass != 0u, 0u)) return 0;
        for (uint32_t i = 0; i < 96u; i++) {
            const uint32_t x0 = sx_top_x(i), y0 = sx_top_y(i), from = sx_low[i >> 3] < 0 ? x0 - 26u : x0 - 1u;
            uint32_t n = 0;
            for (uint32_t r = 0; r < 12u; r++) {
                uint32_t place = 255u, count = 0;
                for (uint32_t x = from; x < from + 39u; x++) {
                    if (!sx_drawn(x, y0 + r)) continue;
                    if (count++ == 0u) place = x + 26u - x0;
                    if (n < 116u) {
                        const uint32_t shift = 16u * (n & 1u), word = 6u + n / 2u;
                        s_gq_row[word] = (s_gq_row[word] & ~(0xffffu << shift)) | (s_sx_px[(y0 + r) * 512u + x] & 0xffffu) << shift;
                        s_sx_shown++;
                    }
                    n++;
                }
                s_gq_row[r / 2u] = (s_gq_row[r / 2u] & ~(0xffffu << (16u * (r & 1u)))) | (place | count << 8) << (16u * (r & 1u));
            }
            SX_NAME("lt-%s-%u-%u", pass ? "w1" : "thru", (unsigned int)(i >> 3), (unsigned int)(i & 7u));
            sx_write(64u);
        }
    }
    return 1;
}

static int sx_draw_lo(void)
{
    static uint32_t sums[12][24];
    for (uint32_t order = 0; order < 6u; order++) {
        if (!sx_draw_tops(0, order)) return 0;
        for (uint32_t i = 0; i < 96u; i += 2u) {
            const uint32_t x0 = sx_top_x(i), y0 = sx_top_y(i), from = sx_low[i >> 3] < 0 ? x0 - 26u : x0 - 1u;
            uint32_t sum = 2166136261u;
            for (uint32_t p = 0; p < 39u * 12u; p++) sum = (sum ^ s_sx_px[(y0 + p / 39u) * 512u + from + p % 39u]) * 16777619u;
            sums[i >> 3][6u * (i >> 1 & 3u) + order] = sum;
        }
    }
    for (uint32_t s = 0; s < 12u; s++) {
        SX_NAME("lo-%u", (unsigned int)s);
        hle_record(s_sx_name, gq_status(), 0, sums[s], 24);
    }
    return 1;
}

static int sx_draw_lc(void)
{
    static const uint32_t colour[3] = {0xff1ec80au, 0xff6414fau, 0xfff0825au};
    if (!sx_ready()) return 0;
    sx_flat(0);
    gq_w(0x50u, 1u);
    for (uint32_t i = 0; i < 24u; i++) {
        const uint32_t t = i / 3u, c = i % 3u;
        sx_vert(0, 0, 0, colour[c], (float)(110 + 256 * (int)(t & 1u) + (c == 1u ? 64 : c == 2u ? sx_far[t] : 0)), (float)(10u + 52u * (t >> 1) + (c == 2u ? 48u : 0u)));
    }
    gq_prim(3u, 0u);
    if (!sx_submit()) return 0;
    for (uint32_t t = 0; t < 8u; t++) {
        static uint32_t pixels[26u * 64u];
        const uint32_t from = 10u + 256u * (t & 1u), y0 = 10u + 52u * (t >> 1);
        uint32_t n = 0;
        memset(pixels, 0xff, sizeof(pixels));
        for (uint32_t r = 0; r < 48u; r++) {
            uint32_t place = 255u, count = 0;
            for (uint32_t x = 0; x < 184u; x++) {
                if (!sx_drawn(from + x, y0 + r)) continue;
                if (count++ == 0u) place = x;
                if (n < 26u * 64u) { pixels[n++] = s_sx_px[(y0 + r) * 512u + from + x]; s_sx_shown++; }
            }
            s_gq_row[r / 2u] = (s_gq_row[r / 2u] & ~(0xffffu << (16u * (r & 1u)))) | (place | count << 8) << (16u * (r & 1u));
        }
        SX_NAME("lc-%u-rows", (unsigned int)t);
        sx_write(24u);
        for (uint32_t k = 0; k < 26u; k++) {
            SX_NAME("lc-%u-%u", (unsigned int)t, (unsigned int)k);
            hle_record(s_sx_name, gq_status(), 0, &pixels[64u * k], 64);
        }
    }
    return 1;
}

static int sx_group_tops(void)
{
    sx_open("lt");
    if (!sx_close("lt", sx_draw_lt())) return 0;
    hle_step("lo");
    if (!sx_draw_lo()) return 0;
    sx_open("lc");
    return sx_close("lc", sx_draw_lc());
}

static int sx_draw_all(void)
{
    static const uint16_t pixels_6419[4][2] = {{153, 12}, {0, 12}, {272, 12}, {1, 12}}, pixels_6099[4][2] = {{12, 13}, {12, 13}, {254, 12}, {58, 23}};
    uint32_t first[5], out[6];
    memset(s_gq_row, 0xff, sizeof(s_gq_row));
    if (!sx_controls()) return 0;
    for (uint32_t i = 0; i < 320u; i++) {       /* i from 256 on is level 1 */
        const uint32_t x = i < 256u ? i & 15u : i & 7u, y = i < 256u ? i >> 4 : i >> 3 & 7u;
        s_gq.tex[SX_N + i] = 0xff010000u | (gq_hash(i) & 0xfe0000u) | (i & 240u) << 8 | (i & 15u) << 4;
        s_gq.tex[SX_W + i] = gq_rgba(x & 1u ? 254u : 0u, y & 1u ? 254u : 0u, i < 256u ? 1u : 129u, 255u);
    }
    if (!sx_whole_pixels("px-6419", pixels_6419, 0) || !sx_group_st()) return 0;
    memcpy(first, s_sx_sum, sizeof(first));
    if (!sx_group_sh() || !sx_whole_pixels("px-6099", pixels_6099, 1) || !sx_group_re() || !sx_group_cull() || !sx_group_edges() ||
        !sx_group_tops()) return 0;
    s_sx_quiet = 1;
    const int ok = sx_group_st();
    s_sx_quiet = 0;
    out[5] = 0;
    for (uint32_t i = 0; i < 5u; i++) { out[i] = s_sx_sum[i]; out[5] += s_sx_sum[i] != first[i]; }
    hle_record("again-st", ok ? "PASS" : "FAIL", 0, out, 6);
    return ok;
}

static int sx_run(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    hle_step("vram-save");
    if (sceGeDrawSync(1) != PSP_GE_LIST_DONE) return 0;
    for (uint32_t i = 0; i < SX_WORDS; i++) { s_sx_save[i] = fb[i]; fb[i] = SX_MARK; }
    const int go_on = sx_draw_all();
    uint32_t back = SX_NONE;
    const int idle = !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
    if (s_sx_why != 0u) s_gq_stop = 0xfffffff0u + s_sx_why;
    if (!idle || s_sx_why == 5u) hle_need_restart(HLE_STEP_LINE("restart-needed"));
    if (idle) {                         /* or the GE may still draw: nothing is touched */
        hle_step("vram-restore");
        back = 0;
        for (uint32_t i = 0; i < SX_WORDS; i++) fb[i] = s_sx_save[i];
        __asm__ volatile("sync" ::: "memory");
        for (uint32_t i = 0; i < SX_WORDS; i++) back += fb[i] != s_sx_save[i];
    }
    hle_record("vram-restore", back == 0u ? "PASS" : "FAIL", 0, &back, 1);
    return go_on;
}
#endif /* GE_CASE_SPRITE_TEXELS */

#if GE_SPRITE_SIZES
/* ---- Smoothed 2D pictures at one texel a pixel, by size (PSP-GE-SPRITE-002, #6489) ----
 * In PSP-GE-SAMPLE-001 a smoothed sprite of 8x8 pixels shows its texels exactly, and each row of one of 12x14 takes 1/16 of the row
 * above. Which sizes are exact: when a side is a power of two, or only when both are? Which ones when the picture is mirrored, made of
 * two triangles, stands elsewhere on the screen or in the texture, has 16-bit corners, or is transformed with w 1?
 *
 * Everything is 8888 with filter 0x101. The texture, 512x512, clamped: red is 240 in odd columns, green 240 in odd rows, blue 160 in columns with
 * u & 2 plus 80 in rows with v & 2. So a 16th of a neighbour is 15 in red or green, and blue says which neighbour it is. Form `rp` has the
 * first 16x16 texels of it, repeating. Before each list the picture is 0x00ffffff, which no texel gives: such a pixel is not drawn.
 *
 * `must-fail`: sceGeListSync of the list -1 and sceGeDrawSync in mode 2, which must be refused; the SDK version the program declares; then the
 * pixels changed by a list without a primitive, by a sprite of width 0 and by one of 16x1.
 * `ctl-<spr|tri>-<1to1|min20>-<u|v>-<n>`: the control, the linear cells of ge-sample with the same corners and texture: 8x8 pixels of 8x8 texels, and 12x14
 * of 20x14. Record n has rows 3 + 4n to 6 + 4n of that case's window, word for word (not drawn: 0).
 *
 * `<form>-<w>x<h>`: one picture of w x h pixels, and of as many texels. sz_forms has each form's place and first texel. A picture as wide as
 * the screen starts in column 0, one as high as it in row 0. Forms: s, a sprite; st, a strip; i16, 16-bit corners; w1, transformed;
 * mu, mv, muv, mirrored in u, v or both; sl, two triangles of a list; so, the lower right corner first; tn, only the x corners swapped, so
 * that u runs down the screen; stu, stv, a mirrored strip; w1t, w1u, a transformed strip and a mirrored transformed sprite; rp, above;
 * hp, half a pixel further right and down; cl, the first two columns and rows left of and above the screen; p1 to p4, places on the screen; t1 to t8,
 * places in the texture, and m1 to m8, the same mirrored in u and v; stm and wm, m8 as a strip and transformed. Forms s, st, i16, w1, mu and mv have
 * all sizes, the others 16 of them.
 * Words:
 *   0 w | h << 16; 1 x | y << 16, the first pixel that is on the screen; 2 u | v << 16, the texture's lowest corner; 3 the form's bits;
 *   4 pixels drawn in the picture's place; 5 pixels drawn elsewhere
 *   6 to 14  the middle row, along x: how many pixels take n sixteenths from a neighbour, n from 0 to 16, two to a word, low half first. The last half: how
 *            many are not drawn, or are no mix of their own texel with one neighbour across and one down
 *   15       the first pixel, counted from the left one, that is not like the one before it (0xffff: none) | how many there are << 16
 *   16       the first pixel's sixteenths | 0x100 if they come from the higher texel | pixels that take from the higher texel << 16
 *   17 to 27 the same for the middle column, along y
 *   28 to 30 all pixels, along x: with 0 sixteenths, with 1 of the lower texel, all others; 31 to 33 the same along y
 *   34       a checksum of all its pixels
 * `sz-sum`: lists; lists that did not end well; pictures; pixels drawn elsewhere, in all. `again`: form s once more at the end: pictures, and how many
 * of them have another checksum.
 *
 * No word may differ between two boots: no time, no address and no list number is recorded.
 *
 * ge-sprite-sizes-two (362, PSP-GE-SPRITE-003) has the same records for other sizes. In 361 every size that was exact as a sprite was
 * a square. Here both sides are powers of two and not the same, 128x128 is new, and 16x16, 64x64, 8x14 and 100x8 are in both programs.
 * Forms: s, st, mu, mv, muv, stu, stv and sl as above, and sm, a strip mirrored in u and v, for all sizes; p2, p4, t3 and t8 for the first
 * three.
 *
 * VRAM 0x100000 to 0x187fff is saved, used and put back; `vram-restore`: words that are not back. After a list that doesn't end nothing more is
 * drawn, `skipped` says 0xfffffff5, and the program refuses to unload. 0xfffffff3: a control failed. */
#define SZ_ROWS 272u
#define SZ_WORDS (512u * SZ_ROWS)
#define SZ_MARK 0x00ffffffu
#define SZ_RING 262144u                 /* where the 16x16 texture, and the control's two of 32x32, start in s_gq.tex */
#define SZ_CTL (SZ_RING + 256u)
#define SZ_COUT 35u

enum { SZ_MU = 1u, SZ_MV = 2u, SZ_STRIP = 4u, SZ_LIST = 8u, SZ_ORDER = 16u, SZ_TURN = 32u, SZ_S16 = 64u, SZ_XF = 128u,
       SZ_REPEAT = 256u, SZ_HALF = 512u, SZ_ALL = 1024u };

struct sz_form { char name[4]; uint16_t bits; int16_t x, y, u, v; };
#if PSP_ORACLE_CASE == GE_CASE_SPRITE_SIZES_TWO
#define SZ_SOME 3u                      /* the first sizes are the ones of every form */
static const struct sz_form sz_forms[] = {
    {"s", SZ_ALL, 8, 8, 8, 8}, {"st", SZ_ALL | SZ_STRIP, 8, 8, 8, 8}, {"mu", SZ_ALL | SZ_MU, 8, 8, 8, 8}, {"mv", SZ_ALL | SZ_MV, 8, 8, 8, 8},
    {"muv", SZ_ALL | SZ_MU | SZ_MV, 8, 8, 8, 8}, {"stu", SZ_ALL | SZ_STRIP | SZ_MU, 8, 8, 8, 8}, {"stv", SZ_ALL | SZ_STRIP | SZ_MV, 8, 8, 8, 8},
    {"sm", SZ_ALL | SZ_STRIP | SZ_MU | SZ_MV, 8, 8, 8, 8}, {"sl", SZ_ALL | SZ_LIST, 8, 8, 8, 8},
    {"p2", 0u, 37, 5, 8, 8}, {"p4", 0u, 300, 171, 8, 8}, {"t3", 0u, 8, 8, 33, 47}, {"t8", 0u, 8, 8, 400, 400},
};
static const uint16_t sz_sizes[][2] = {
    {8, 16}, {16, 8}, {64, 32}, {1, 8}, {8, 1}, {2, 16}, {16, 2}, {4, 8}, {8, 4}, {16, 32}, {32, 16}, {32, 64}, {16, 64}, {64, 16}, {8, 64}, {64, 8},
    {64, 256}, {256, 64}, {128, 64}, {64, 128}, {256, 128}, {128, 256}, {128, 128}, {16, 16}, {64, 64}, {8, 14}, {100, 8},
};
#else
#define SZ_SOME 16u
static const struct sz_form sz_forms[] = {
    {"s", SZ_ALL, 8, 8, 8, 8}, {"st", SZ_ALL | SZ_STRIP, 8, 8, 8, 8}, {"mu", SZ_ALL | SZ_MU, 8, 8, 8, 8}, {"mv", SZ_ALL | SZ_MV, 8, 8, 8, 8},
    {"i16", SZ_ALL | SZ_S16, 8, 8, 8, 8}, {"w1", SZ_ALL | SZ_XF, 8, 8, 8, 8},
    {"muv", SZ_MU | SZ_MV, 8, 8, 8, 8}, {"sl", SZ_LIST, 8, 8, 8, 8}, {"so", SZ_ORDER, 8, 8, 8, 8}, {"tn", SZ_TURN, 8, 8, 8, 8},
    {"stu", SZ_STRIP | SZ_MU, 8, 8, 8, 8}, {"stv", SZ_STRIP | SZ_MV, 8, 8, 8, 8}, {"w1t", SZ_XF | SZ_STRIP, 8, 8, 8, 8},
    {"w1u", SZ_XF | SZ_MU, 8, 8, 8, 8}, {"rp", SZ_REPEAT, 8, 8, 8, 8}, {"hp", SZ_HALF, 8, 8, 8, 8}, {"cl", 0u, -2, -2, 8, 8},
    {"p1", 0u, 1, 3, 8, 8}, {"p2", 0u, 37, 5, 8, 8}, {"p3", 0u, 255, 100, 8, 8}, {"p4", 0u, 300, 171, 8, 8},
    {"t1", 0u, 8, 8, 1, 1}, {"t2", 0u, 8, 8, 16, 16}, {"t3", 0u, 8, 8, 33, 47}, {"t4", 0u, 8, 8, 64, 128}, {"t5", 0u, 8, 8, 129, 300},
    {"t6", 0u, 8, 8, 255, 255}, {"t7", 0u, 8, 8, 257, 129}, {"t8", 0u, 8, 8, 400, 400},
    {"m1", SZ_MU | SZ_MV, 8, 8, 1, 1}, {"m2", SZ_MU | SZ_MV, 8, 8, 16, 16}, {"m3", SZ_MU | SZ_MV, 8, 8, 33, 47}, {"m4", SZ_MU | SZ_MV, 8, 8, 64, 128},
    {"m5", SZ_MU | SZ_MV, 8, 8, 129, 300}, {"m6", SZ_MU | SZ_MV, 8, 8, 255, 255}, {"m7", SZ_MU | SZ_MV, 8, 8, 257, 129},
    {"m8", SZ_MU | SZ_MV, 8, 8, 400, 400}, {"stm", SZ_STRIP | SZ_MU | SZ_MV, 8, 8, 400, 400}, {"wm", SZ_XF | SZ_MU | SZ_MV, 8, 8, 400, 400},
};
/* The first 16 are the ones of every form. */
static const uint16_t sz_sizes[][2] = {
    {8, 8}, {14, 14}, {8, 14}, {14, 8}, {12, 14}, {16, 16}, {32, 20}, {20, 32}, {3, 3}, {7, 7}, {12, 20}, {60, 28}, {33, 33}, {100, 8}, {8, 100}, {64, 64},
    {1, 1}, {2, 2}, {4, 4}, {5, 5}, {6, 6}, {9, 9}, {10, 10}, {11, 11}, {12, 12}, {13, 13}, {15, 15}, {17, 17}, {20, 20}, {24, 24}, {28, 28}, {30, 30},
    {31, 31}, {32, 32}, {48, 48}, {96, 96}, {100, 100}, {200, 200}, {256, 256}, {180, 32}, {128, 27}, {256, 20}, {166, 26}, {480, 272},
    {1, 7}, {7, 1}, {2, 3}, {3, 2}, {16, 12}, {12, 16}, {64, 30}, {30, 64}, {16, 272}, {32, 272}, {64, 272}, {480, 32},
};
#endif
#define SZ_FORMS (sizeof(sz_forms) / sizeof(sz_forms[0]))
#define SZ_SIZES (sizeof(sz_sizes) / sizeof(sz_sizes[0]))
static uint32_t s_sz_save[SZ_WORDS], s_sz_px[SZ_WORDS], s_sz_first[SZ_SIZES], s_sz_sum[4], s_sz_why;

static uint32_t sz_texel(uint32_t u, uint32_t v)
{
    return gq_rgba(u & 1u ? 240u : 0u, v & 1u ? 240u : 0u, (u & 2u ? 160u : 0u) + (v & 2u ? 80u : 0u), 255u);
}

static int sz_ready(void)
{
    return !gq_late() && !s_hle_stop_requested && !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
}

/* The state of every list. Textures: 0 the 512x512 one, 1 its first 16x16 texels, repeating, 2 and 3 the control's. */
static void sz_state(uint32_t texture)
{
    static const uint32_t start[4] = {0u, SZ_RING, SZ_CTL, SZ_CTL + 1024u}, width[4] = {512u, 16u, 32u, 32u}, size[4] = {0x0909u, 0x0404u, 0x0505u, 0x0505u};
    const uint32_t tex = GQ_PHYS(&s_gq.tex[start[texture]]), full = 511u | (SZ_ROWS - 1u) << 10;
    gq_begin(3u, 3u, width[texture], 9u, 0x101u, 11u, 0u);
    gq_w(0x9eu, 0x190000u);                     /* behind the picture; depth is neither tested nor written */
    gq_w(0x16u, full); gq_w(0xd5u, full);
    gq_w(0xa0u, tex); gq_w(0xa8u, (tex >> 8 & 0x000f0000u) | width[texture]); gq_w(0xb8u, size[texture]);
    if (texture == 1u) gq_w(0xc7u, 0u);
}

static void sz_vert(uint32_t bits, int u, int v, int x, int y)
{
    const float half = bits & SZ_HALF ? 0.5f : 0.0f;
    if (bits & SZ_XF) {
        gq_vert((float)u / 512.0f, (float)v / 512.0f, 0xffffffffu, (float)x / 256.0f - 1.0f, (float)y / 256.0f - 1.0f, 0.0f);
    } else if (!(bits & SZ_S16)) {
        gq_vert((float)u, (float)v, 0xffffffffu, (float)x + half, (float)y + half, 0.0f);
    } else if (s_gq_v + 4u <= GQ_VTX_WORDS) {   /* u, v, the colour, x, y, z and two bytes of nothing */
        uint32_t *const o = &s_gq.vtx[s_gq_v];
        o[0] = ((uint32_t)u & 0xffffu) | (uint32_t)v << 16; o[1] = 0xffffffffu;
        o[2] = ((uint32_t)x & 0xffffu) | (uint32_t)y << 16; o[3] = 0u;
        s_gq_v += 4u;
    }
}

/* The picture (x0, y0) to (x1, y1) with texel (u0, v0) in its first corner and (u1, v1) in its second. */
static void sz_put(uint32_t bits, int u0, int v0, int u1, int v1, int x0, int y0, int x1, int y1)
{
    static const uint8_t order[6] = {0, 1, 2, 2, 1, 3};
    const uint32_t at = GQ_PHYS(s_gq.vtx), count = bits & SZ_STRIP ? 4u : bits & SZ_LIST ? 6u : 2u;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t c = count == 6u ? order[i] : count == 4u ? i : bits & SZ_ORDER ? 3u - 3u * i : 3u * i;
        sz_vert(bits, c & 1u ? u1 : u0, c & 2u ? v1 : v0, c & 1u ? x1 : x0, c & 2u ? y1 : y0);
    }
    if (!(bits & SZ_S16)) {
        gq_prim(count == 4u ? 4u : count == 6u ? 3u : 6u, 0u);
        return;
    }
    gq_w(0x12u, 0x0080011eu);                   /* through, 16-bit texels, 8888 colour, 16-bit places; a sprite */
    gq_w(0x10u, at >> 8 & 0x000f0000u);
    gq_w(0x01u, at);
    gq_w(0x04u, 6u << 16 | 2u);
}

/* Runs the list, takes the picture into s_sz_px and makes it empty again. 0: nothing more may be drawn. */
static int sz_submit(uint32_t *drawn)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    __asm__ volatile("sync" ::: "memory");
    const int ok = gq_submit(NULL) && !s_gq_pending && s_gq_out[4] <= GQ_WAIT_FREED;
    s_sz_sum[0]++;
    s_sz_sum[1] += !ok;
    if (s_gq_out[4] == GQ_WAIT_DEADLINE || s_gq_pending) s_sz_why = 5u;
    *drawn = 0;
    if (!ok) return 0;
    for (uint32_t i = 0; i < SZ_WORDS; i++) {
        const uint32_t p = s_sz_px[i] = fb[i];
        if (p == SZ_MARK) continue;
        fb[i] = SZ_MARK;
        ++*drawn;
    }
    __asm__ volatile("sync" ::: "memory");
    return 1;
}

static int sz_controls(void)
{
    static const int16_t corner[2][8] = {{4, 4, 12, 12, 8, 8, 16, 16}, {4, 4, 16, 18, 6, 8, 26, 22}};
    uint32_t out[6], drawn;
    hle_step("must-fail");
    out[0] = (uint32_t)sceGeListSync(-1, 1);
    out[1] = (uint32_t)sceGeDrawSync(2);
    out[2] = (uint32_t)sceKernelGetCompiledSdkVersion();
    for (uint32_t k = 0; k < 3u; k++) {
        if (!sz_ready()) return 0;
        sz_state(0u);
        if (k != 0u) sz_put(0u, 8, 8, 24, 9, 8, 8, k == 1u ? 8 : 24, 9);
        if (!sz_submit(&out[3u + k])) return 0;
    }
    const int good = (out[0] & out[1]) >> 31 != 0u && out[3] == 0u && out[4] == 0u && out[5] == 16u;
    hle_record("must-fail", good ? "PASS" : "FAIL", 0, out, 6);
    if (!good) { s_sz_why = 3u; return 0; }
    for (uint32_t i = 0; i < 8u; i++) {
        const int16_t *const c = corner[i >> 1 & 1u];
        char name[28];
        if (!sz_ready()) return 0;
        sz_state(2u + (i & 1u));
        sz_put(i & 4u ? SZ_LIST : 0u, c[4], c[5], c[6], c[7], c[0], c[1], c[2], c[3]);
        if (!sz_submit(&drawn)) return 0;
        for (uint32_t n = 0; n < 4u; n++) {
            for (uint32_t k = 0; k < 64u; k++) {
                const uint32_t p = s_sz_px[(3u + 4u * n + k / 16u) * 512u + 3u + k % 16u];
                s_gq_row[k] = p == SZ_MARK ? 0u : p;
            }
            snprintf(name, sizeof(name), "ctl-%s-%s-%c-%u", i & 4u ? "tri" : "spr", i & 2u ? "min20" : "1to1", i & 1u ? 'v' : 'u', (unsigned int)n);
            hle_record(name, gq_status(), 0, s_gq_row, 64);
        }
    }
    return 1;
}

/* a and b with weights 16 - k and k, cut, in each of three bytes */
static uint32_t sz_mix(uint32_t a, uint32_t b, uint32_t k)
{
    uint32_t r = 0;
    for (uint32_t s = 0; s < 24u; s += 8u) r |= ((a >> s & 255u) * (16u - k) + (b >> s & 255u) * k) >> 4 << s;
    return r;
}

/* What pixel p, whose own texel is (u, v), takes from a neighbour in u (got[0]) and in v (got[1]): its sixteenths, | 0x100 for the
 * higher texel. Both are 17 when no such mix gives p. */
static void sz_share(uint32_t p, uint32_t u, uint32_t v, uint32_t *got)
{
    const uint32_t red = p & 255u, green = p >> 8 & 255u;
    got[0] = got[1] = 17u;
    if (red % 15u != 0u || green > 240u || red > 240u) return;
    const uint32_t k = u & 1u ? 16u - red / 15u : red / 15u, m = v & 1u ? 16u - green / 15u : green / 15u;
    for (uint32_t i = 0; i < 4u; i++) {
        const uint32_t across = i & 1u ? u + 1u : u - 1u, down = i & 2u ? v + 1u : v - 1u;
        if ((k == 0u && (i & 1u) != 0u) || (m == 0u && (i & 2u) != 0u)) continue;
        if (sz_mix(sz_mix(sz_texel(u, v), sz_texel(across, v), k), sz_mix(sz_texel(u, down), sz_texel(across, down), k), m) != (p & 0xffffffu)) continue;
        got[0] = k | (i & 1u) << 8;
        got[1] = m | (i & 2u) << 7;
        return;
    }
}

/* One line's eleven words: words 6 to 16, or 17 to 27. */
struct sz_line { uint32_t n, last, *out; };
static void sz_count(struct sz_line *l, uint32_t got)
{
    const uint32_t k = got & 31u;
    l->out[k / 2u] += 1u << (16u * (k & 1u));
    if (l->n == 0u) l->out[10] = got;
    else if (got != l->last) {
        if (l->out[9] >> 16 == 0u) l->out[9] = l->n;
        l->out[9] += 1u << 16;
    }
    if (got & 0x100u) l->out[10] += 1u << 16;
    l->last = got;
    l->n++;
}

/* One picture. With again, only its checksum is compared with that of form s, and nothing is written. Returns 0 when nothing more may be drawn. */
static int sz_cell(const struct sz_form *f, uint32_t size, uint32_t *again)
{
    const int w = sz_sizes[size][0], h = sz_sizes[size][1], turned = (f->bits & SZ_TURN) != 0u;
    const int x = w == 480 ? 0 : f->x, y = h == 272 ? 0 : f->y, across = turned ? h : w, down = turned ? w : h;
    const int left = x < 0 ? 0 : x, top = y < 0 ? 0 : y;
    const uint32_t middle = (uint32_t)(top + (y + h - top) / 2), centre = (uint32_t)(left + (x + w - left) / 2);
    uint32_t out[SZ_COUT], drawn, inside = 0, sum = 2166136261u;
    char name[20];
    if (!sz_ready()) return 0;
    sz_state(f->bits & SZ_REPEAT ? 1u : 0u);
    if (f->bits & SZ_XF) {
        gq_transform(0);
        gq_wf(0x42u, 256.0f); gq_wf(0x43u, 256.0f);
        gq_w(0x4cu, (2048u - 256u) << 4); gq_w(0x4du, (2048u - 256u) << 4);
    }
    {
        const int u0 = f->u + (f->bits & SZ_MU ? across : 0), u1 = f->u + (f->bits & SZ_MU ? 0 : across);
        const int v0 = f->v + (f->bits & SZ_MV ? down : 0), v1 = f->v + (f->bits & SZ_MV ? 0 : down);
        /* Turned, u belongs to the upper and the lower corner and v to the right and the left one: v runs to the right from v0. */
        if (turned) sz_put(f->bits, u0, v1, u1, v0, x + w, y, x, y + h);
        else sz_put(f->bits, u0, v0, u1, v1, x, y, x + w, y + h);
    }
    if (!sz_submit(&drawn)) return 0;
    memset(out, 0, sizeof(out));
    struct sz_line row = {0u, 0u, &out[6]}, column = {0u, 0u, &out[17]};
    out[15] = out[26] = 0xffffu;
    for (int py = top; py < y + h; py++) {
        for (int px = left; px < x + w; px++) {
            const uint32_t p = s_sz_px[(uint32_t)py * 512u + (uint32_t)px];
            const int i = turned ? py - y : px - x, j = turned ? px - x : py - y;
            const uint32_t u = (uint32_t)(f->u + (f->bits & SZ_MU ? across - 1 - i : i)), v = (uint32_t)(f->v + (f->bits & SZ_MV ? down - 1 - j : j));
            uint32_t got[2] = {17u, 17u};
            if (p != SZ_MARK) { inside++; if (again == NULL) sz_share(p, u, v, got); }
            sum = (sum ^ p) * 16777619u;
            if (again != NULL) continue;
            const uint32_t a = got[turned], b = got[1 - turned];
            if ((uint32_t)py == middle) sz_count(&row, a);
            if ((uint32_t)px == centre) sz_count(&column, b);
            out[a < 2u ? 28u + a : 30u]++;
            out[b < 2u ? 31u + b : 33u]++;
        }
    }
    s_sz_sum[2]++;
    s_sz_sum[3] += drawn - inside;
    if (again != NULL) { again[0]++; again[1] += sum != s_sz_first[size]; return 1; }
    if (f == sz_forms) s_sz_first[size] = sum;
    out[0] = (uint32_t)w | (uint32_t)h << 16; out[1] = (uint32_t)left | (uint32_t)top << 16; out[2] = (uint32_t)f->u | (uint32_t)f->v << 16;
    out[3] = f->bits; out[4] = inside; out[5] = drawn - inside; out[34] = sum;
    snprintf(name, sizeof(name), "%s-%ux%u", f->name, (unsigned int)w, (unsigned int)h);
    hle_record(name, inside != 0u ? gq_status() : "FAIL", 0, out, SZ_COUT);
    return 1;
}

static int sz_draw_all(void)
{
    uint32_t again[2] = {0u, 0u};
    for (uint32_t i = 0; i < SZ_RING; i++) s_gq.tex[i] = sz_texel(i % 512u, i / 512u);
    for (uint32_t i = 0; i < 256u; i++) s_gq.tex[SZ_RING + i] = sz_texel(i % 16u, i / 16u);
    for (uint32_t i = 0; i < 2048u; i++) {      /* ge-sample's textures: blue marks the odd columns, or the odd rows */
        const uint32_t u = i % 32u, v = i / 32u % 32u;
        s_gq.tex[SZ_CTL + i] = gq_rgba(8u * u, 8u * v, (i < 1024u ? u : v) & 1u ? 255u : 0u, 255u);
    }
    if (!sz_controls()) return 0;
    for (uint32_t f = 0; f < SZ_FORMS; f++) {
        hle_step(sz_forms[f].name);
        for (uint32_t s = 0; s < (sz_forms[f].bits & SZ_ALL ? SZ_SIZES : SZ_SOME); s++) {
            if (!sz_cell(&sz_forms[f], s, NULL)) return 0;
        }
    }
    hle_step("again");
    for (uint32_t s = 0; s < SZ_SIZES; s++) {
        if (!sz_cell(&sz_forms[0], s, again)) return 0;
    }
    hle_record("again", again[1] == 0u ? "PASS" : "FAIL", 0, again, 2);
    hle_record("sz-sum", s_sz_sum[1] == 0u ? "PASS" : "FAIL", 0, s_sz_sum, 4);
    return 1;
}

static int sz_run(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    hle_step("vram-save");
    if (sceGeDrawSync(1) != PSP_GE_LIST_DONE) return 0;
    for (uint32_t i = 0; i < SZ_WORDS; i++) { s_sz_save[i] = fb[i]; fb[i] = SZ_MARK; }
    const int go_on = sz_draw_all();
    uint32_t back = 0xffffffffu;
    const int idle = !s_gq_pending && sceGeDrawSync(1) == PSP_GE_LIST_DONE;
    if (s_sz_why != 0u) s_gq_stop = 0xfffffff0u + s_sz_why;
    if (!idle || s_sz_why == 5u) hle_need_restart(HLE_STEP_LINE("restart-needed"));
    if (idle) {                         /* or the GE may still draw: nothing is touched */
        hle_step("vram-restore");
        back = 0;
        for (uint32_t i = 0; i < SZ_WORDS; i++) fb[i] = s_sz_save[i];
        __asm__ volatile("sync" ::: "memory");
        for (uint32_t i = 0; i < SZ_WORDS; i++) back += fb[i] != s_sz_save[i];
    }
    hle_record("vram-restore", back == 0u ? "PASS" : "FAIL", 0, &back, 1);
    return go_on;
}
#endif /* GE_SPRITE_SIZES */

#if GQ_MENU
static int gp_run(void)
{
    volatile uint32_t *const fb = (volatile uint32_t *)(uintptr_t)GQ_VRAM(GQ_FB);
    uint32_t wrong[2] = {GP_WORDS + GP_GUARD, 1u};
    hle_step("vram-save");
    for (uint32_t i = 0; i < GP_WORDS + GP_GUARD; i++) s_gp_save[i] = fb[i];
#if PSP_ORACLE_CASE == GE_CASE_DEPTH_VIEWS
    const int go_on = dv_run();
#else
    const int go_on = gp_run_next() && gp_run_mirror() && gp_run_lines() && gp_run_clear();
#endif
    hle_step("vram-restore");
    for (uint32_t tries = 0; tries < GP_TRIES && wrong[1] != 0u; tries++) {     /* again after a frame of the menu */
        for (uint32_t i = 0; i < GP_WORDS + GP_GUARD; i++) fb[i] = s_gp_save[i];
        __asm__ volatile("sync" ::: "memory");
        wrong[1] = 0;
        for (uint32_t i = 0; i < GP_WORDS + GP_GUARD; i++) wrong[1] += fb[i] != s_gp_save[i];
    }
    hle_record("vram-restore", wrong[1] == 0u ? "PASS" : "FAIL", 0, wrong, 2);
    return go_on;
}
#endif /* GQ_MENU */


static int gq_run(void)
{
#if GQ_MENU
    return gp_run();
#elif PSP_ORACLE_CASE == GE_CASE_REGION
    return rg_run();
#elif PSP_ORACLE_CASE == GE_CASE_TALL
    return tall_run();
#elif PSP_ORACLE_CASE == GE_CASE_MIP_CHAINS
    return mc_run();
#elif PSP_ORACLE_CASE == GE_CASE_RAM_TARGET
    return rt_run();
#elif PSP_ORACLE_CASE == GE_CASE_LINE_TEXELS
    return lt_run();
#elif PSP_ORACLE_CASE == GE_CASE_WIDE
    return ww_run();
#elif PSP_ORACLE_CASE == GE_CASE_SPRITE_TEXELS
    return sx_run();
#elif GE_SPRITE_SIZES
    return sz_run();
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_STEPS
    return gx_run();
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_BLEND
    return gq_run_blend();
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_TEXFUNC
    return gq_run_texfunc();
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_TARGET
    return gq_run_target();
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_FILTER
    return gq_run_filter();
#elif PSP_ORACLE_CASE == GE_CASE_EXACT_RASTER
    return gq_run_raster();
#else
    return gq_run_target() && gq_run_filter() && gq_run_raster();
#endif
}

static int hle_run(void)
{
#if !GQ_MENU
    const uint32_t refusal = gs_scanout_refusal();
    if (refusal != 0u) {
        hle_record("skipped", "SKIP", refusal, NULL, 0);
        return 1;
    }
#endif
    s_gq_started = sceKernelGetSystemTimeLow();
    if (!gq_run()) hle_record("skipped", "SKIP", s_gq_stop, NULL, 0);    /* a list did not end, or the time is up */
    return 1;
}

#endif /* GE_CASE_EXACT_* */

/* ------------------------------------------------------------------------- */
#if (PSP_ORACLE_CASE >= GE_CASE_TIME_VERTEX && PSP_ORACLE_CASE <= GE_CASE_TIME_MISC) || PSP_ORACLE_CASE == GE_CASE_TIME_ALL

/* ==== GE time of the classes ge-timing did not cover (PSP-GE-TIME-001 to -005, #6092) ====
 * src/rt/ge.c's GE time model charges a class PSP-GE-TIMING-001 did not measure as the nearest measured one, marked
 * UNMEASURED_NEAREST. These cases time those classes, each case with a few classes already measured as controls.
 *
 *   ge-time-vertex (275)   transformed vertices: index sizes and indexed 16- and 8-bit positions, 16-bit colours, 8- and 16-bit
 *                          texture coordinates, normals and weights, 0 to 4 lights and light kinds, morphing, formats games
 *                          use, and last Bezier and spline patches.
 *   ge-time-through (276)  through mode: attribute formats, strips, fans, sprites, points, lines by length and
 *                          direction, and triangle against sprite spans by width.
 *   ge-time-texture (277)  texture formats, sides from 8 to 512, not square, swizzled, in eDRAM, one linear filter, and
 *                          texels skipped or repeated; last DXT3 and DXT5.
 *   ge-time-fill (278)     fill by span width and pixel format, depth on narrow spans, clears, and every per-pixel state on 8888
 *                          and 5650.
 *   ge-time-misc (279)     CLUT loads by size, texture switches, transformed triangles by size with their pixels, and
 *                          last block transfers by direction, texel size and row length.
 *   ge-time-all (1275)     -fill, -through, -texture, -vertex and -misc in one launch, with the same records.
 *
 * Method: microseconds from just before sceGeListEnQueue to the first sceGeDrawSync(1) poll that reads done, at
 * 222/111 MHz, buffers in cached RAM written back first. No GE callback is registered, so none can outlive the probe.
 * A cell runs one list with a little work and one with four times as much, GT2_REPS times each; both lists set up the
 * same state and end the same way, so the difference of their medians holds only the extra work. result: thousandths
 * of a bus clock per unit, from that difference. Words: units of the small and the large list, their command words,
 * min, median and max us of the small list, the same of the large one, median us until the enqueue returned (large
 * list), completed runs, timeouts, the last enqueue error, the unit (0 vertex, 1 primitive, 2 pixel, 3 patch, 4 byte,
 * 5 CLUT entry). `setup` holds the clocks.
 *
 * Every list is queued with a GE context and waited for at most GT2_DEADLINE_US; its cell's step line is written first. After
 * one that did not end the GE is reset once, and every later cell writes its record as SKIP without a list, so that the stream keeps
 * its shape and the cells before it count (result: 0xffffffff; after four minutes 0xfffffffe; with a framebuffer scanned out
 * its address, and then for every record). The slowest cell known, 8888-512-x2, needs 0.13 s for its large list. The case draws only when no
 * framebuffer is scanned out (gs_scanout_refusal, the game context), writes only VRAM 0x100000 to 0x1fffff and its own
 * RAM, and puts the clocks back at the end. No SIGNAL, no flash, no stored settings. */

#include <psppower.h>

#define GT2_PART(c) (PSP_ORACLE_CASE == (c) || PSP_ORACLE_CASE == GE_CASE_TIME_ALL)
#define GT2_RUN_US 240000000u       /* no new cell after this long */
#define GT2_FB 0x00100000u
#define GT2_ZB 0x00180000u
#define GT2_REPS 5u
#define GT2_DEADLINE_US 1000000u
#define GT2_LIST_WORDS 8192u
#define GT2_VTX_BYTES (192u * 1024u)
#define GT2_BATCH 768u              /* vertices a PRIM; the same ones are drawn again for more work */
#define GT2_W 480u
#define GT2_H 256u

enum { GT2_VERTEX, GT2_PRIM, GT2_PIXEL, GT2_PATCH, GT2_BYTE, GT2_ENTRY };

static struct {
    uint32_t tex[512u * 512u];
    uint32_t clut[1024];
    uint8_t vtx[GT2_VTX_BYTES];
    uint32_t idx[GT2_BATCH];
    uint32_t list[GT2_LIST_WORDS];
} s_gt2 __attribute__((aligned(64)));
static PspGeContext s_gt2_ctx __attribute__((aligned(64)));
static uint32_t s_gt2_n, s_gt2_bus;

#ifndef GT2_PHYS                    /* a host check of the lists may map them elsewhere */
#define GT2_PHYS(p) ((uint32_t)(uintptr_t)(p) & 0x0fffffffu)
#endif

/* Why no further cell may start: 0 while one may. Set once, by a refused launch, a list that did not end, or the time. */
static uint32_t s_gt2_started, s_gt2_stop;
static int gt2_stopped(void)
{
    if (s_gt2_stop == 0u && sceKernelGetSystemTimeLow() - s_gt2_started >= GT2_RUN_US) s_gt2_stop = 0xfffffffeu;
    return s_gt2_stop != 0u;
}

static void gt2_w(uint32_t cmd, uint32_t data)
{
    if (s_gt2_n < GT2_LIST_WORDS) s_gt2.list[s_gt2_n++] = cmd << 24 | (data & 0x00ffffffu);
}

static uint32_t gt2_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void gt2_wf(uint32_t cmd, float f)
{
    gt2_w(cmd, gt2_bits(f) >> 8);
}

#if GT2_PART(GE_CASE_TIME_TEXTURE) || GT2_PART(GE_CASE_TIME_MISC)
/* A guest address in two registers: low 24 bits, then bits 24 to 27 above `low` (a buffer width). */
static void gt2_addr(uint32_t cmd, uint32_t cmd_high, uint32_t at, uint32_t low)
{
    gt2_w(cmd, at);
    gt2_w(cmd_high, (at >> 8 & 0x000f0000u) | low);
}
#endif

/* Full base state: 8888 target, everything per pixel off, identity transform with x, y in -1..1 over 480x256. */
static void gt2_begin(void)
{
    static const uint8_t zero[] = {0x13, 0x15, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23,
                                   0x24, 0x25, 0x27, 0x28, 0x4a, 0x4b, 0x51, 0x53, 0x54, 0x5e, 0xc0, 0xc2, 0xc6, 0xc7, 0xc8, 0xca, 0xcd,
                                   0xcf, 0xd3, 0xd4, 0xd6, 0xd9, 0xda, 0xdd, 0xe0, 0xe1, 0xe8, 0xe9, 0x44};
    s_gt2_n = 0;
    for (uint32_t i = 0; i < sizeof(zero); i++) gt2_w(zero[i], 0);
    gt2_w(0x9cu, GT2_FB); gt2_w(0x9du, 512u); gt2_w(0xd2u, 3u);
    gt2_w(0x9eu, GT2_ZB); gt2_w(0x9fu, 512u);
    gt2_w(0x16u, (GT2_W - 1u) | (GT2_H - 1u) << 10); gt2_w(0xd5u, (GT2_W - 1u) | (GT2_H - 1u) << 10);
    gt2_w(0xd7u, 0xffffu); gt2_w(0x50u, 1u); gt2_w(0xe7u, 1u); gt2_w(0xdbu, 0x00ff0001u); gt2_w(0xd8u, 1u);
    gt2_w(0xdcu, 0x00ff0001u); gt2_w(0xdeu, 1u); gt2_w(0xe6u, 3u); gt2_w(0xdfu, 0x32u); gt2_wf(0xceu, 1.0f);
    gt2_w(0x55u, 0xffffffu); gt2_w(0x56u, 0xffffffu); gt2_w(0x57u, 0xffffffu); gt2_w(0x58u, 0xffu); gt2_wf(0x5bu, 4.0f);
    gt2_w(0x5cu, 0x202020u); gt2_w(0x5du, 0xffu); gt2_w(0xc9u, 3u); gt2_wf(0x48u, 1.0f); gt2_wf(0x49u, 1.0f);
    for (uint32_t m = 0; m < 3u; m++) {
        gt2_w(0x3au + 2u * m, 0);
        for (uint32_t i = 0; i < (m == 2u ? 16u : 12u); i++) gt2_wf(0x3bu + 2u * m, i % (m == 2u ? 5u : 4u) == 0u ? 1.0f : 0.0f);
    }
    gt2_wf(0x42u, (float)GT2_W / 2.0f); gt2_wf(0x43u, -(float)GT2_H / 2.0f);
    gt2_wf(0x45u, 2048.0f); gt2_wf(0x46u, 2048.0f); gt2_wf(0x47u, 32768.0f);
    gt2_w(0x4cu, (2048u - GT2_W / 2u) << 4); gt2_w(0x4du, (2048u - GT2_H / 2u) << 4);
}

static uint32_t gt2_median(uint32_t *v, uint32_t n)
{
    for (uint32_t i = 1; i < n; i++) {
        for (uint32_t j = i; j > 0u && v[j - 1u] > v[j]; j--) {
            const uint32_t t = v[j]; v[j] = v[j - 1u]; v[j - 1u] = t;
        }
    }
    return n ? v[n / 2u] : 0xffffffffu;
}

/* Adds `passes` passes of a cell's work to the list, after its state, and returns their units. */
typedef uint32_t (*gt2_build)(const uint32_t *a, uint32_t passes);

/* One cell. Returns 1: a cell that may not run any more still writes its record. */
static int gt2_cell(const char *name, uint32_t unit, gt2_build build, const uint32_t *a, uint32_t passes)
{
    uint32_t out[15];
    int idle = 1;
    memset(out, 0, sizeof(out));
    if (gt2_stopped()) {
        hle_record(name, "SKIP", s_gt2_stop, out, 15);
        return 1;
    }
    hle_step(name);
    for (uint32_t s = 0; s < 2u && idle; s++) {
        uint32_t done[GT2_REPS], enq[GT2_REPS], n = 0;
        PspGeListArgs args;
        gt2_begin();
        out[s] = build(a, s ? 4u * passes : passes);
        gt2_w(0x0fu, 0);
        gt2_w(0x0cu, 0);
        out[2u + s] = s_gt2_n;
        memset(&args, 0, sizeof(args));
        args.size = sizeof(args);
        args.context = &s_gt2_ctx;
        sceKernelDcacheWritebackAll();
        for (uint32_t r = 0; r < GT2_REPS && idle; r++) {
            uint32_t t = 0;
            const uint32_t t0 = sceKernelGetSystemTimeLow();
            const int qid = sceGeListEnQueue(s_gt2.list, NULL, -1, &args);
            const uint32_t t1 = sceKernelGetSystemTimeLow();
            if (qid < 0) {
                out[13] = (uint32_t)qid;
                continue;
            }
            for (;;) {
                const int state = sceGeDrawSync(1);
                t = sceKernelGetSystemTimeLow();
                if (state == PSP_GE_LIST_DONE) break;
                if (t - t0 >= GT2_DEADLINE_US) {
                    out[12]++;
                    idle = 0;
                    break;
                }
            }
            if (!idle) break;
            done[n] = t - t0; enq[n++] = t1 - t0;
        }
        const uint32_t med = gt2_median(done, n);
        out[4u + 3u * s] = n ? done[0] : 0xffffffffu; out[5u + 3u * s] = med; out[6u + 3u * s] = n ? done[n - 1u] : 0xffffffffu;
        out[10] = gt2_median(enq, n); out[11] += n;
    }
    if (!idle) {                    /* reset the queue once, wait at most half a second for an idle GE, then stop */
        PspGeBreakParam param;
        memset(&param, 0, sizeof(param));
        (void)sceGeBreak(1, &param);
        for (uint32_t i = 0; i < 5000u && sceGeDrawSync(1) != PSP_GE_LIST_DONE; i++) sceKernelDelayThread(100);
        s_gt2_stop = 0xffffffffu;
    }
    out[14] = unit;
    const uint32_t us = out[8] - out[5], units = out[1] - out[0];
    const int ok = out[11] == 2u * GT2_REPS;
    hle_record(name, ok ? "PASS" : idle ? "FAIL" : "TIMEOUT",
               ok && units ? (uint32_t)((uint64_t)us * s_gt2_bus * 1000u / units) : 0xffffffffu, out, 15);
    return 1;
}

static uint32_t gt2_size(uint32_t fmt)
{
    return fmt == 3u ? 4u : fmt;
}

/* One vertex attribute: a float, or a signed 16- or 8-bit fraction. */
static void gt2_put(uint8_t *p, uint32_t fmt, float v)
{
    if (fmt == 3u) {
        memcpy(p, &v, 4);
    } else if (fmt == 2u) {
        const int16_t q = (int16_t)(v * 32767.0f);
        memcpy(p, &q, 2);
    } else if (fmt == 1u) {
        *(int8_t *)p = (int8_t)(v * 127.0f);
    }
}

/* Lay out `vtype` and write GT2_BATCH vertices; (x, y)(i) gives a position, in pixels in through mode. Returns the stride. */
static uint32_t gt2_pack(uint32_t vtype, void (*at)(const uint32_t *a, uint32_t i, float *xyuv), const uint32_t *a, uint32_t count)
{
    const uint32_t tf = vtype & 3u, cf = vtype >> 2 & 7u, nf = vtype >> 5 & 3u, pf = vtype >> 7 & 3u, wf = vtype >> 9 & 3u;
    const uint32_t nw = wf ? (vtype >> 14 & 7u) + 1u : 0u, morph = (vtype >> 18 & 7u) + 1u, through = vtype >> 23 & 1u;
    const uint32_t size[5] = {gt2_size(wf), gt2_size(tf), cf == 7u ? 4u : cf ? 2u : 0u, gt2_size(nf), gt2_size(pf)};
    const uint32_t num[5] = {nw, 2u, 1u, 3u, 3u};
    uint32_t off[5], end = 0, align = 1;
    for (uint32_t i = 0; i < 5u; i++) {
        if (size[i]) end = (end + size[i] - 1u) & ~(size[i] - 1u);
        off[i] = end;
        end += size[i] * num[i];
        if (size[i] > align) align = size[i];
    }
    const uint32_t one = (end + align - 1u) & ~(align - 1u);
    if (one * morph * count > GT2_VTX_BYTES) return 0;
    memset(s_gt2.vtx, 0, one * morph * count);
    for (uint32_t i = 0; i < count * morph; i++) {
        uint8_t *v = s_gt2.vtx + i * one;
        float p[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        at(a, i / morph, p);
        for (uint32_t w = 0; w < nw; w++) gt2_put(v + off[0] + w * size[0], wf, 1.0f / (float)nw);
        if (cf) memset(v + off[2], 0xff, size[2]);
        if (nf) gt2_put(v + off[3] + 2u * size[3], nf, 1.0f);
        for (uint32_t k = 0; k < 2u; k++) {
            if (through && pf == 2u) {
                const int16_t q = (int16_t)p[k];
                memcpy(v + off[4] + k * 2u, &q, 2);
            } else {
                gt2_put(v + off[4] + k * size[4], pf, p[k]);
            }
            if (through && tf == 2u) {
                const int16_t q = (int16_t)p[2u + k];
                memcpy(v + off[1] + k * 2u, &q, 2);
            } else {
                gt2_put(v + off[1] + k * size[1], tf, p[2u + k]);
            }
        }
    }
    return one * morph;
}

/* `passes` PRIMs over the same `count` vertices. */
static void gt2_prims(uint32_t type, uint32_t vtype, uint32_t count, uint32_t passes)
{
    const uint32_t at = GT2_PHYS(s_gt2.vtx), idx = GT2_PHYS(s_gt2.idx);
    gt2_w(0x12u, vtype);
    for (uint32_t i = 0; i < passes; i++) {
        gt2_w(0x10u, at >> 8 & 0x000f0000u);
        gt2_w(0x01u, at);
        if (vtype >> 11 & 3u) gt2_w(0x02u, idx);
        gt2_w(0x04u, type << 16 | count);
    }
}

#define GT2_COUNT(t) ((uint32_t)(sizeof(t) / sizeof((t)[0])))
#define GT2_THROUGH 0x00800000u
#define GT2_P8 0x080u
#define GT2_P16 0x100u
#define GT2_PF 0x180u
#define GT2_C565 0x010u
#define GT2_C5551 0x014u
#define GT2_C4444 0x018u
#define GT2_C8888 0x01cu
#define GT2_T8 0x001u
#define GT2_T16 0x002u
#define GT2_TF 0x003u
#define GT2_N8 0x020u
#define GT2_N16 0x040u
#define GT2_NF 0x060u
#define GT2_WT(fmt, n) ((uint32_t)(fmt) << 9 | ((uint32_t)(n) - 1u) << 14)
#define GT2_I(fmt) ((uint32_t)(fmt) << 11)
#define GT2_MORPH(n) (((uint32_t)(n) - 1u) << 18)

#if PSP_ORACLE_CASE != GE_CASE_TIME_VERTEX     /* so the joined case has it too */
/* Sprites of w x h that tile the target; two vertices each. a[0], a[1]: w, h; a[2]: texels a pixel, times 16. */
static void gt2_at_tile(const uint32_t *a, uint32_t i, float *p)
{
    const uint32_t cols = GT2_W / a[0], k = i / 2u, x = (k % cols + (i & 1u)) * a[0], y = (k / cols + (i & 1u)) * a[1];
    p[0] = (float)x; p[1] = (float)y;
    p[2] = (float)(x * a[2] / 16u); p[3] = (float)(y * a[2] / 16u);
}

#if PSP_ORACLE_CASE != GE_CASE_TIME_MISC
static uint32_t gt2_tiles(const uint32_t *a)
{
    const uint32_t n = 2u * (GT2_W / a[0]) * (GT2_H / a[1]);
    return n < GT2_BATCH ? n : GT2_BATCH;
}
#endif
#endif

#if GT2_PART(GE_CASE_TIME_VERTEX) || GT2_PART(GE_CASE_TIME_THROUGH)
/* Three consecutive vertices always span a triangle of about two pixels, in a list or a strip. a[1]: 1 in through mode. */
static void gt2_at_tiny(const uint32_t *a, uint32_t i, float *p)
{
    const float d = a[1] ? 2.0f : 2.0f / 127.0f;
    p[0] = (i & 1u) ? d : 0.0f;
    p[1] = (i >> 1 & 1u) ? d : 0.0f;
    if (a[1]) { p[0] += 240.0f; p[1] += 128.0f; }
}
#endif

#if GT2_PART(GE_CASE_TIME_VERTEX)
/* a[0]: vertex type; a[1]: 0; a[2]: lights; a[3]: the lights' type register; a[4]: index pattern, 0 rising, 1 every
 * vertex once in 255, 2 three vertices over and over; a[5]: primitive */
static uint32_t gt2_vertices(const uint32_t *a, uint32_t passes)
{
    const uint32_t vtype = a[0], idx = vtype >> 11 & 3u;
    if (!gt2_pack(vtype, gt2_at_tiny, a, GT2_BATCH)) return 0;
    for (uint32_t i = 0; i < GT2_BATCH && idx; i++) {
        const uint32_t v = a[4] == 0u ? i : a[4] == 1u ? i % 255u : i % 3u;
        if (idx == 1u) ((uint8_t *)s_gt2.idx)[i] = (uint8_t)v;
        else if (idx == 2u) ((uint16_t *)s_gt2.idx)[i] = (uint16_t)v;
        else s_gt2.idx[i] = v;
    }
    if (vtype >> 9 & 3u) {
        gt2_w(0x2au, 0);
        for (uint32_t i = 0; i < 96u; i++) gt2_wf(0x2bu, i % 12u % 4u == 0u ? 1.0f : 0.0f);
    }
    for (uint32_t i = 0; i < 8u; i++) gt2_wf(0x2cu + i, 1.0f / (float)((vtype >> 18 & 7u) + 1u));
    if (a[2] != 0xffu) {
        gt2_w(0x17u, 1);
        for (uint32_t l = 0; l < 4u; l++) {
            gt2_w(0x18u + l, l < a[2]);
            gt2_w(0x5fu + l, a[3]);
            for (uint32_t i = 0; i < 3u; i++) {
                gt2_wf(0x63u + 3u * l + i, i == 2u ? 1.0f : 0.25f);
                gt2_wf(0x6fu + 3u * l + i, i == 2u ? -1.0f : 0.0f);
                gt2_wf(0x7bu + 3u * l + i, i == 0u ? 1.0f : 0.1f);
                gt2_w(0x8fu + 3u * l + i, 0x404040u);
            }
            gt2_wf(0x87u + l, 2.0f); gt2_wf(0x8bu + l, 0.5f);
        }
    }
    gt2_prims(a[5], vtype, GT2_BATCH, passes);
    return GT2_BATCH * passes;
}

/* a[0]: spline, a[1], a[2]: control points in u and v, a[3]: division; a[4]: vertex type */
static void gt2_at_patch(const uint32_t *a, uint32_t i, float *p)
{
    p[0] = (float)(i % a[1]) / (float)(a[1] - 1u) * 0.125f;     /* 30 x 16 pixels */
    p[1] = (float)(i / a[1]) / (float)(a[2] - 1u) * 0.125f;
}

static uint32_t gt2_patches(const uint32_t *a, uint32_t passes)
{
    const uint32_t at = GT2_PHYS(s_gt2.vtx);
    if (!gt2_pack(a[4], gt2_at_patch, a, a[1] * a[2])) return 0;
    gt2_w(0x36u, a[3] | a[3] << 8); gt2_w(0x37u, 0); gt2_w(0x38u, 0);
    gt2_w(0x12u, a[4]);
    for (uint32_t i = 0; i < passes; i++) {
        gt2_w(0x10u, at >> 8 & 0x000f0000u);
        gt2_w(0x01u, at);
        gt2_w(a[0] ? 0x06u : 0x05u, a[1] | a[2] << 8 | (a[0] ? 0x0f0000u : 0u));
    }
    return passes;
}

static int gt2_run_vertex(void)
{
    static const struct { const char *name; uint32_t a[6]; } cell[] = {
        {"c-pos32", {GT2_PF, 0, 0xff, 0, 0, 3}}, {"c-pos16", {GT2_P16, 0, 0xff, 0, 0, 3}},
        {"c-pos8", {GT2_P8, 0, 0xff, 0, 0, 3}}, {"c-strip", {GT2_PF, 0, 0xff, 0, 0, 4}},
        {"fan", {GT2_PF, 0, 0xff, 0, 0, 5}},
        {"i16", {GT2_PF | GT2_I(2), 0, 0xff, 0, 0, 3}}, {"i16-255", {GT2_PF | GT2_I(2), 0, 0xff, 0, 1, 3}},
        {"i16-same", {GT2_PF | GT2_I(2), 0, 0xff, 0, 2, 3}}, {"i8-255", {GT2_PF | GT2_I(1), 0, 0xff, 0, 1, 3}},
        {"i8-same", {GT2_PF | GT2_I(1), 0, 0xff, 0, 2, 3}}, {"i32", {GT2_PF | GT2_I(3), 0, 0xff, 0, 0, 3}},
        {"i16-pos16", {GT2_P16 | GT2_I(2), 0, 0xff, 0, 0, 3}}, {"i16-pos8", {GT2_P8 | GT2_I(2), 0, 0xff, 0, 0, 3}},
        {"i8-pos16", {GT2_P16 | GT2_I(1), 0, 0xff, 0, 1, 3}}, {"i8-pos8", {GT2_P8 | GT2_I(1), 0, 0xff, 0, 1, 3}},
        {"i16-strip", {GT2_PF | GT2_I(2), 0, 0xff, 0, 0, 4}},
        {"c-col8888", {GT2_PF | GT2_C8888, 0, 0xff, 0, 0, 3}}, {"col565", {GT2_PF | GT2_C565, 0, 0xff, 0, 0, 3}},
        {"col5551", {GT2_PF | GT2_C5551, 0, 0xff, 0, 0, 3}}, {"col4444", {GT2_PF | GT2_C4444, 0, 0xff, 0, 0, 3}},
        {"c-uv32", {GT2_PF | GT2_TF, 0, 0xff, 0, 0, 3}}, {"uv16", {GT2_PF | GT2_T16, 0, 0xff, 0, 0, 3}},
        {"uv8", {GT2_PF | GT2_T8, 0, 0xff, 0, 0, 3}}, {"c-nrm32", {GT2_PF | GT2_NF, 0, 0xff, 0, 0, 3}},
        {"nrm16", {GT2_PF | GT2_N16, 0, 0xff, 0, 0, 3}}, {"nrm8", {GT2_PF | GT2_N8, 0, 0xff, 0, 0, 3}},
        {"p16-c565", {GT2_P16 | GT2_C565, 0, 0xff, 0, 0, 3}}, {"p16-uv16", {GT2_P16 | GT2_T16, 0, 0xff, 0, 0, 3}},
        {"p16-n8", {GT2_P16 | GT2_N8, 0, 0xff, 0, 0, 3}}, {"p8-uv8", {GT2_P8 | GT2_T8, 0, 0xff, 0, 0, 3}},
        {"p16-uv16-c565", {GT2_P16 | GT2_T16 | GT2_C565, 0, 0xff, 0, 0, 3}},
        {"p16-uv16-n8", {GT2_P16 | GT2_T16 | GT2_N8, 0, 0xff, 0, 0, 3}},
        {"p16-uv8-n8", {GT2_P16 | GT2_T8 | GT2_N8, 0, 0xff, 0, 0, 3}},
        {"pf-uvf-c8888", {GT2_PF | GT2_TF | GT2_C8888, 0, 0xff, 0, 0, 3}},
        {"pf-uvf-nf", {GT2_PF | GT2_TF | GT2_NF, 0, 0xff, 0, 0, 3}},
        {"p16-all16-i16", {GT2_P16 | GT2_T16 | GT2_C565 | GT2_N8 | GT2_I(2), 0, 0xff, 0, 0, 3}},
        {"c-w32-1", {GT2_PF | GT2_WT(3, 1), 0, 0xff, 0, 0, 3}}, {"w16-1", {GT2_PF | GT2_WT(2, 1), 0, 0xff, 0, 0, 3}},
        {"w8-1", {GT2_PF | GT2_WT(1, 1), 0, 0xff, 0, 0, 3}}, {"w32-2", {GT2_PF | GT2_WT(3, 2), 0, 0xff, 0, 0, 3}},
        {"w32-3", {GT2_PF | GT2_WT(3, 3), 0, 0xff, 0, 0, 3}}, {"c-w32-4", {GT2_PF | GT2_WT(3, 4), 0, 0xff, 0, 0, 3}},
        {"w16-4", {GT2_PF | GT2_WT(2, 4), 0, 0xff, 0, 0, 3}}, {"w8-4", {GT2_PF | GT2_WT(1, 4), 0, 0xff, 0, 0, 3}},
        {"w16-8", {GT2_PF | GT2_WT(2, 8), 0, 0xff, 0, 0, 3}}, {"w8-8", {GT2_PF | GT2_WT(1, 8), 0, 0xff, 0, 0, 3}},
        {"w8-4-p16-n8", {GT2_P16 | GT2_N8 | GT2_WT(1, 4), 0, 0xff, 0, 0, 3}},
        {"w8-8-p16-n8-uv16", {GT2_P16 | GT2_N8 | GT2_T16 | GT2_WT(1, 8), 0, 0xff, 0, 0, 3}},
        {"c-lights0", {GT2_PF | GT2_NF, 0, 0, 0, 0, 3}}, {"c-lights1", {GT2_PF | GT2_NF, 0, 1, 0, 0, 3}},
        {"lights2", {GT2_PF | GT2_NF, 0, 2, 0, 0, 3}}, {"lights3", {GT2_PF | GT2_NF, 0, 3, 0, 0, 3}},
        {"c-lights4", {GT2_PF | GT2_NF, 0, 4, 0, 0, 3}}, {"dir-spec1", {GT2_PF | GT2_NF, 0, 1, 1, 0, 3}},
        {"dir-spec4", {GT2_PF | GT2_NF, 0, 4, 1, 0, 3}}, {"dir-pow4", {GT2_PF | GT2_NF, 0, 4, 2, 0, 3}},
        {"point1", {GT2_PF | GT2_NF, 0, 1, 0x100, 0, 3}}, {"point4", {GT2_PF | GT2_NF, 0, 4, 0x100, 0, 3}},
        {"spot1", {GT2_PF | GT2_NF, 0, 1, 0x200, 0, 3}}, {"spot4", {GT2_PF | GT2_NF, 0, 4, 0x200, 0, 3}},
        {"spot-spec4", {GT2_PF | GT2_NF, 0, 4, 0x201, 0, 3}}, {"lights4-p16-n8", {GT2_P16 | GT2_N8, 0, 4, 0, 0, 3}},
        {"morph2", {GT2_PF | GT2_MORPH(2), 0, 0xff, 0, 0, 3}}, {"morph4", {GT2_PF | GT2_MORPH(4), 0, 0xff, 0, 0, 3}},
        {"morph8", {GT2_PF | GT2_MORPH(8), 0, 0xff, 0, 0, 3}}, {"morph2-p16", {GT2_P16 | GT2_MORPH(2), 0, 0xff, 0, 0, 3}},
        {"morph2-nf", {GT2_PF | GT2_NF | GT2_MORPH(2), 0, 0xff, 0, 0, 3}},
    };
    static const struct { const char *name; uint32_t a[5]; } patch[] = {
        {"bez-4x4-1", {0, 4, 4, 1, GT2_PF}}, {"bez-4x4-2", {0, 4, 4, 2, GT2_PF}}, {"bez-4x4-4", {0, 4, 4, 4, GT2_PF}},
        {"bez-4x4-8", {0, 4, 4, 8, GT2_PF}}, {"bez-4x4-16", {0, 4, 4, 16, GT2_PF}}, {"bez-7x7-4", {0, 7, 7, 4, GT2_PF}},
        {"bez-4x4-4-p16", {0, 4, 4, 4, GT2_P16}}, {"bez-4x4-4-uvc", {0, 4, 4, 4, GT2_PF | GT2_TF | GT2_C8888}},
        {"spl-4x4-4", {1, 4, 4, 4, GT2_PF}}, {"spl-4x4-8", {1, 4, 4, 8, GT2_PF}}, {"spl-7x7-4", {1, 7, 7, 4, GT2_PF}},
    };
    int ok = 1;
    for (uint32_t i = 0; i < GT2_COUNT(cell) && ok; i++) ok = gt2_cell(cell[i].name, GT2_VERTEX, gt2_vertices, cell[i].a, 6u);
    for (uint32_t i = 0; i < GT2_COUNT(patch) && ok; i++) ok = gt2_cell(patch[i].name, GT2_PATCH, gt2_patches, patch[i].a, 64u);
    return ok;
}
#endif

#if GT2_PART(GE_CASE_TIME_THROUGH)
/* a[0]: vertex type, a[1]: 1, a[2]: primitive type, a[3]: vertices a primitive (0: a strip or fan) */
static uint32_t gt2_tinies(const uint32_t *a, uint32_t passes)
{
    if (!gt2_pack(a[0], gt2_at_tiny, a, GT2_BATCH)) return 0;
    gt2_prims(a[2], a[0], GT2_BATCH, passes);
    return passes * (a[3] ? GT2_BATCH / a[3] : GT2_BATCH - 2u);
}

/* a[0], a[1]: a line's dx, dy; a[2]: 1 for a strip that goes there and back */
static void gt2_at_line(const uint32_t *a, uint32_t i, float *p)
{
    const uint32_t k = a[2] ? 0u : i / 2u;
    p[0] = (float)(k % 8u * 4u + (i & 1u ? a[0] : 0u));
    p[1] = (float)(k / 8u % 32u * 2u + (i & 1u ? a[1] : 0u));
}

static uint32_t gt2_lines(const uint32_t *a, uint32_t passes)
{
    const uint32_t vtype = GT2_THROUGH | GT2_P16 | GT2_C8888;
    if (!gt2_pack(vtype, gt2_at_line, a, 128u)) return 0;
    gt2_prims(a[2] ? 2u : 1u, vtype, 128u, passes);
    return passes * (a[2] ? 127u : 64u);
}

/* The tiles of gt2_at_tile as two triangles each. */
static void gt2_at_quad(const uint32_t *a, uint32_t i, float *p)
{
    static const uint8_t corner[6] = {0, 1, 2, 2, 1, 3};
    const uint32_t cols = GT2_W / a[0], k = i / 6u, c = corner[i % 6u];
    p[0] = (float)((k % cols + (c & 1u)) * a[0]); p[1] = (float)((k / cols + (c >> 1)) * a[1]);
}

/* a[0], a[1]: w, h; a[2]: 0; a[3]: 1 for triangles, 0 for sprites */
static uint32_t gt2_spans(const uint32_t *a, uint32_t passes)
{
    const uint32_t vtype = GT2_THROUGH | GT2_P16 | GT2_C8888, tiles = gt2_tiles(a) / 2u;
    const uint32_t use = a[3] && tiles > GT2_BATCH / 6u ? GT2_BATCH / 6u : tiles, count = use * (a[3] ? 6u : 2u);
    if (!gt2_pack(vtype, a[3] ? gt2_at_quad : gt2_at_tile, a, count)) return 0;
    gt2_prims(a[3] ? 3u : 6u, vtype, count, passes);
    return passes * use * a[0] * a[1];
}

static int gt2_run_through(void)
{
    static const struct { const char *name; uint32_t a[4]; } tiny[] = {
        {"c-tri-p16-c8888", {GT2_THROUGH | GT2_P16 | GT2_C8888, 1, 3, 3}}, {"tri-p16", {GT2_THROUGH | GT2_P16, 1, 3, 3}},
        {"tri-pf", {GT2_THROUGH | GT2_PF, 1, 3, 3}}, {"tri-p16-c565", {GT2_THROUGH | GT2_P16 | GT2_C565, 1, 3, 3}},
        {"tri-p16-c4444", {GT2_THROUGH | GT2_P16 | GT2_C4444, 1, 3, 3}}, {"tri-p16-uv16", {GT2_THROUGH | GT2_P16 | GT2_T16, 1, 3, 3}},
        {"tri-pf-uvf", {GT2_THROUGH | GT2_PF | GT2_TF, 1, 3, 3}},
        {"tri-p16-uv16-c8888", {GT2_THROUGH | GT2_P16 | GT2_T16 | GT2_C8888, 1, 3, 3}},
        {"tri-pf-uvf-c8888", {GT2_THROUGH | GT2_PF | GT2_TF | GT2_C8888, 1, 3, 3}},
        {"strip", {GT2_THROUGH | GT2_P16 | GT2_C8888, 1, 4, 0}}, {"thru-fan", {GT2_THROUGH | GT2_P16 | GT2_C8888, 1, 5, 0}},
        {"sprite", {GT2_THROUGH | GT2_P16 | GT2_C8888, 1, 6, 2}}, {"sprite-uv16", {GT2_THROUGH | GT2_P16 | GT2_T16, 1, 6, 2}},
        {"sprite-pf-uvf", {GT2_THROUGH | GT2_PF | GT2_TF, 1, 6, 2}}, {"point", {GT2_THROUGH | GT2_P16 | GT2_C8888, 1, 0, 1}},
        {"point-pf", {GT2_THROUGH | GT2_PF | GT2_C8888, 1, 0, 1}},
    };
    static const uint16_t line[][3] = {{1, 0, 0}, {8, 0, 0}, {32, 0, 0}, {128, 0, 0}, {400, 0, 0}, {0, 8, 0}, {0, 32, 0},
                                       {0, 128, 0}, {8, 8, 0}, {32, 32, 0}, {128, 128, 0}, {128, 32, 0}, {32, 128, 0},
                                       {8, 0, 1}, {32, 32, 1}, {128, 0, 1}};
    static const uint16_t span[][2] = {{2, 16}, {4, 16}, {8, 16}, {16, 16}, {32, 16}, {40, 16}, {48, 16}, {60, 16}, {80, 16},
                                       {160, 16}, {480, 16}, {8, 128}, {32, 128}, {480, 128}, {480, 4}, {32, 2}};
    char name[28];
    int ok = 1;
    for (uint32_t i = 0; i < GT2_COUNT(tiny) && ok; i++) ok = gt2_cell(tiny[i].name, GT2_PRIM, gt2_tinies, tiny[i].a, 6u);
    for (uint32_t i = 0; i < 2u * GT2_COUNT(span) && ok; i++) {
        const uint32_t w = span[i / 2u][0], h = span[i / 2u][1], a[4] = {w, h, 0u, i & 1u};
        snprintf(name, sizeof(name), "%s-%ux%u", i & 1u ? "tris" : "spr", (unsigned int)w, (unsigned int)h);
        ok = gt2_cell(name, GT2_PIXEL, gt2_spans, a, w * h < 512u ? 8u : 2u);
    }
    for (uint32_t i = 0; i < GT2_COUNT(line) && ok; i++) {
        const uint32_t a[3] = {line[i][0], line[i][1], line[i][2]};
        snprintf(name, sizeof(name), "line%s-%ux%u", a[2] ? "s" : "", (unsigned int)a[0], (unsigned int)a[1]);
        ok = gt2_cell(name, GT2_PRIM, gt2_lines, a, a[0] + a[1] < 40u ? 32u : 6u);
    }
    return ok;
}
#endif

#if GT2_PART(GE_CASE_TIME_TEXTURE) || GT2_PART(GE_CASE_TIME_MISC)
/* Bind a texture: format, log2 sides, swizzle, filter word, 1 for eDRAM. */
static void gt2_texture(uint32_t fmt, uint32_t lw, uint32_t lh, uint32_t swizzle, uint32_t filter, uint32_t vram)
{
    const uint32_t at = vram ? 0x04000000u : GT2_PHYS(s_gt2.tex), clut = GT2_PHYS(s_gt2.clut), w = 1u << lw;
    gt2_w(0x1eu, 1); gt2_w(0xc2u, swizzle); gt2_w(0xc3u, fmt);
    gt2_addr(0xa0u, 0xa8u, at, w < 32u ? 32u : w);
    gt2_w(0xb8u, lh << 8 | lw); gt2_w(0xc6u, filter);
    if (fmt >= 4u && fmt <= 7u) {
        gt2_addr(0xb0u, 0xb1u, clut, 0u);
        gt2_w(0xc5u, 0x00ff03u); gt2_w(0xc4u, fmt == 4u ? 2u : 32u);
    }
    gt2_w(0xcbu, 0);
}
#endif

#if GT2_PART(GE_CASE_TIME_TEXTURE)
/* a[0], a[1], a[2]: the tiles, a[3] format, a[4] log2 w | log2 h << 4, a[5] swizzle, a[6] filter, a[7] eDRAM */
static uint32_t gt2_textured(const uint32_t *a, uint32_t passes)
{
    const uint32_t vtype = GT2_THROUGH | GT2_P16 | GT2_T16, count = gt2_tiles(a);
    if (!gt2_pack(vtype, gt2_at_tile, a, count)) return 0;
    gt2_texture(a[3], a[4] & 15u, a[4] >> 4, a[5], a[6], a[7]);
    gt2_prims(6u, vtype, count, passes);
    return passes * count / 2u * a[0] * a[1];
}

static int gt2_run_texture(void)
{
    /* format, log2 w, log2 h, swizzle, filter, eDRAM, texels a pixel x 16 */
    static const struct { const char *name; uint16_t v[7]; } cell[] = {
        {"c-565-64", {0, 6, 6, 0, 0, 0, 16}}, {"c-565-512", {0, 9, 9, 0, 0, 0, 16}}, {"c-8888-64", {3, 6, 6, 0, 0, 0, 16}},
        {"c-8888-512", {3, 9, 9, 0, 0, 0, 16}}, {"c-t8-512", {5, 9, 9, 0, 0, 0, 16}}, {"c-8888s-512", {3, 9, 9, 1, 0, 0, 16}},
        {"5551-64", {1, 6, 6, 0, 0, 0, 16}}, {"5551-512", {1, 9, 9, 0, 0, 0, 16}}, {"5551s-512", {1, 9, 9, 1, 0, 0, 16}},
        {"4444-64", {2, 6, 6, 0, 0, 0, 16}}, {"4444-512", {2, 9, 9, 0, 0, 0, 16}}, {"4444s-512", {2, 9, 9, 1, 0, 0, 16}},
        {"t16-64", {6, 6, 6, 0, 0, 0, 16}}, {"t16-512", {6, 9, 9, 0, 0, 0, 16}}, {"t32-64", {7, 6, 6, 0, 0, 0, 16}},
        {"t32-512", {7, 9, 9, 0, 0, 0, 16}}, {"t4-128", {4, 7, 7, 0, 0, 0, 16}}, {"t4-256", {4, 8, 8, 0, 0, 0, 16}},
        {"t4s-128", {4, 7, 7, 1, 0, 0, 16}}, {"t4s-256", {4, 8, 8, 1, 0, 0, 16}}, {"t8s-64", {5, 6, 6, 1, 0, 0, 16}},
        {"t8s-128", {5, 7, 7, 1, 0, 0, 16}}, {"t8s-256", {5, 8, 8, 1, 0, 0, 16}}, {"565s-128", {0, 7, 7, 1, 0, 0, 16}},
        {"565s-256", {0, 8, 8, 1, 0, 0, 16}}, {"8888s-32", {3, 5, 5, 1, 0, 0, 16}}, {"8888-8", {3, 3, 3, 0, 0, 0, 16}},
        {"8888-16", {3, 4, 4, 0, 0, 0, 16}}, {"8888-32", {3, 5, 5, 0, 0, 0, 16}}, {"565-16", {0, 4, 4, 0, 0, 0, 16}},
        {"565-32", {0, 5, 5, 0, 0, 0, 16}}, {"t8-32", {5, 5, 5, 0, 0, 0, 16}}, {"8888-64x32", {3, 6, 5, 0, 0, 0, 16}},
        {"8888-32x64", {3, 5, 6, 0, 0, 0, 16}}, {"8888-512x64", {3, 9, 6, 0, 0, 0, 16}}, {"8888-64x512", {3, 6, 9, 0, 0, 0, 16}},
        {"8888-256x128", {3, 8, 7, 0, 0, 0, 16}}, {"8888-128x256", {3, 7, 8, 0, 0, 0, 16}}, {"565-512x64", {0, 9, 6, 0, 0, 0, 16}},
        {"565-64x512", {0, 6, 9, 0, 0, 0, 16}}, {"565-128x64", {0, 7, 6, 0, 0, 0, 16}}, {"t8-512x64", {5, 9, 6, 0, 0, 0, 16}},
        {"t8-64x512", {5, 6, 9, 0, 0, 0, 16}}, {"t8-128x64", {5, 7, 6, 0, 0, 0, 16}}, {"t8s-512x256", {5, 9, 8, 1, 0, 0, 16}},
        {"t4-512x256", {4, 9, 8, 0, 0, 0, 16}},
        {"8888-512-mag", {3, 9, 9, 0, 0x100, 0, 16}}, {"8888-512-min", {3, 9, 9, 0, 0x001, 0, 16}},
        {"8888-512-lin", {3, 9, 9, 0, 0x101, 0, 16}}, {"t8s-256-lin", {5, 8, 8, 1, 0x101, 0, 16}},
        {"4444s-256-lin", {2, 8, 8, 1, 0x101, 0, 16}}, {"565-64-lin", {0, 6, 6, 0, 0x101, 0, 16}},
        {"8888s-64-lin", {3, 6, 6, 1, 0x101, 0, 16}},
        {"8888-512-half", {3, 9, 9, 0, 0, 0, 8}}, {"8888-512-halflin", {3, 9, 9, 0, 0x101, 0, 8}},
        {"8888-512-x2", {3, 9, 9, 0, 0, 0, 32}}, {"8888-512-x4", {3, 9, 9, 0, 0, 0, 64}}, {"t8s-512-half", {5, 9, 9, 1, 0, 0, 8}},
        {"t8s-512-x2", {5, 9, 9, 1, 0, 0, 32}}, {"t8s-512-x4", {5, 9, 9, 1, 0, 0, 64}}, {"8888s-512-half", {3, 9, 9, 1, 0, 0, 8}},
        {"8888s-512-x2", {3, 9, 9, 1, 0, 0, 32}}, {"8888s-512-x2lin", {3, 9, 9, 1, 0x101, 0, 32}},
        {"v-8888-64", {3, 6, 6, 0, 0, 1, 16}}, {"v-8888-512", {3, 9, 9, 0, 0, 1, 16}}, {"v-8888s-512", {3, 9, 9, 1, 0, 1, 16}},
        {"v-565-512", {0, 9, 9, 0, 0, 1, 16}}, {"v-565s-512", {0, 9, 9, 1, 0, 1, 16}}, {"v-t8-512", {5, 9, 9, 0, 0, 1, 16}},
        {"v-t8s-512", {5, 9, 9, 1, 0, 1, 16}}, {"v-t4s-512", {4, 9, 9, 1, 0, 1, 16}}, {"v-8888-512-lin", {3, 9, 9, 0, 0x101, 1, 16}},
        {"c-dxt1-512", {8, 9, 9, 0, 0, 0, 16}}, {"dxt3-64", {9, 6, 6, 0, 0, 0, 16}}, {"dxt3-512", {9, 9, 9, 0, 0, 0, 16}},
        {"dxt5-64", {10, 6, 6, 0, 0, 0, 16}}, {"dxt5-512", {10, 9, 9, 0, 0, 0, 16}}, {"dxt5-512-lin", {10, 9, 9, 0, 0x101, 0, 16}},
    };
    int ok = 1;
    for (uint32_t i = 0; i < GT2_COUNT(cell) && ok; i++) {
        const uint16_t *v = cell[i].v;
        const uint32_t a[8] = {60u, 256u, v[6], v[0], (uint32_t)v[1] | (uint32_t)v[2] << 4, v[3], v[4], v[5]};
        ok = gt2_cell(cell[i].name, GT2_PIXEL, gt2_textured, a, 1u);
    }
    return ok;
}
#endif

#if GT2_PART(GE_CASE_TIME_FILL)
/* a[0], a[1]: the tiles; a[2]: 0; a[3]: pixel format; a[4] to a[7]: state words */
static uint32_t gt2_filled(const uint32_t *a, uint32_t passes)
{
    const uint32_t vtype = GT2_THROUGH | GT2_P16 | GT2_C8888, count = gt2_tiles(a);
    if (!gt2_pack(vtype, gt2_at_tile, a, count)) return 0;
    gt2_w(0xd2u, a[3]);
    for (uint32_t i = 4; i < 8u; i++) {
        if (a[i]) gt2_w(a[i] >> 24, a[i]);
    }
    gt2_prims(6u, vtype, count, passes);
    return passes * count / 2u * a[0] * a[1];
}

static int gt2_run_fill(void)
{
    static const char *const format[4] = {"565", "5551", "4444", "8888"};
    static const uint8_t width[16] = {4, 8, 16, 24, 32, 33, 34, 36, 40, 47, 48, 56, 60, 63, 64, 96};
    static const uint8_t narrow[6] = {4, 8, 16, 32, 48, 64};
    static const struct { const char *name; uint32_t w[4]; } state[] = {
        {"base", {0, 0, 0, 0}}, {"blend", {0x21000001u, 0xdf000032u, 0, 0}}, {"blend-add", {0x21000001u, 0xdf0000a2u, 0xe1ffffffu, 0}},
        {"blend-min", {0x21000001u, 0xdf000332u, 0, 0}}, {"atest", {0x22000001u, 0xdbff1006u, 0, 0}},
        {"atest-fail", {0x22000001u, 0xdbff0000u, 0, 0}}, {"dither", {0x20000001u, 0, 0, 0}}, {"fog", {0x1f000001u, 0, 0, 0}},
        {"sten-keep", {0x24000001u, 0, 0, 0}}, {"sten-repl", {0x24000001u, 0xdcff5a01u, 0xdd020202u, 0}},
        {"sten-incr", {0x24000001u, 0xdd040404u, 0, 0}}, {"sten-fail", {0x24000001u, 0xdcff0000u, 0, 0}},
        {"ctest", {0x27000001u, 0xd8000003u, 0xda00ffffu, 0}}, {"ctest-fail", {0x27000001u, 0xd8000000u, 0, 0}},
        {"logic-xor", {0x28000001u, 0xe6000006u, 0, 0}}, {"logic-copy", {0x28000001u, 0, 0, 0}},
        {"mask-rgb", {0xe80f0f0fu, 0, 0, 0}}, {"mask-all", {0xe8ffffffu, 0xe90000ffu, 0, 0}}, {"mask-a", {0xe90000ffu, 0, 0, 0}},
        {"z-test", {0x23000001u, 0, 0, 0}}, {"z-write", {0x23000001u, 0xe7000000u, 0, 0}}, {"z-fail", {0x23000001u, 0xde000000u, 0, 0}},
        {"blend-z", {0x21000001u, 0x23000001u, 0xe7000000u, 0}}, {"blend-dith", {0x21000001u, 0x20000001u, 0, 0}},
        {"aa", {0x25000001u, 0, 0, 0}},
        {"clr-c", {0xd3000101u, 0, 0, 0}}, {"clr-a", {0xd3000201u, 0, 0, 0}}, {"clr-ca", {0xd3000301u, 0, 0, 0}},
        {"clr-z", {0xd3000401u, 0, 0, 0}}, {"clr-cz", {0xd3000501u, 0, 0, 0}}, {"clr-caz", {0xd3000701u, 0, 0, 0}},
    };
    char name[28];
    int ok = 1;
    for (uint32_t f = 0; f < 4u; f++) {
        for (uint32_t i = 0; i < sizeof(width) && ok; i++) {
            if ((f == 1u || f == 2u) && i % 4u) continue;       /* 5551 and 4444: 4, 32, 40 and 60 wide */
            const uint32_t a[8] = {width[i], 16u, 0u, f, 0u, 0u, 0u, 0u};
            snprintf(name, sizeof(name), "w%u-%s", (unsigned int)width[i], format[f]);
            ok = gt2_cell(name, GT2_PIXEL, gt2_filled, a, 2u);
        }
    }
    for (uint32_t i = 0; i < 2u * GT2_COUNT(state) && ok; i++) {
        const uint32_t f = i & 1u ? 0u : 3u, *w = state[i / 2u].w, a[8] = {60u, 256u, 0u, f, w[0], w[1], w[2], w[3]};
        snprintf(name, sizeof(name), "%s-%s", state[i / 2u].name, format[f]);
        ok = gt2_cell(name, GT2_PIXEL, gt2_filled, a, 2u);
    }
    for (uint32_t i = 0; i < 24u && ok; i++) {       /* depth test and write, and a colour clear, on narrow spans */
        const uint32_t f = i & 1u ? 0u : 3u, clear = i / 12u, w = narrow[i / 2u % 6u];
        const uint32_t a[8] = {w, 16u, 0u, f, clear ? 0xd3000101u : 0x23000001u, 0xe7000000u, 0u, 0u};
        snprintf(name, sizeof(name), "%s-w%u-%s", clear ? "clr" : "z", (unsigned int)w, format[f]);
        ok = gt2_cell(name, GT2_PIXEL, gt2_filled, a, 2u);
    }
    return ok;
}
#endif

#if GT2_PART(GE_CASE_TIME_MISC)
/* a[0]: CLUT format, a[1]: 32-byte blocks */
static uint32_t gt2_cluts(const uint32_t *a, uint32_t passes)
{
    gt2_addr(0xb0u, 0xb1u, GT2_PHYS(s_gt2.clut), 0u);
    gt2_w(0xc5u, 0xff00u | a[0]);
    for (uint32_t i = 0; i < 64u * passes; i++) gt2_w(0xc4u, a[1]);
    return 64u * passes * a[1] * (a[0] == 3u ? 8u : 16u);
}

/* A 16x16 sprite each, with before it: 0 nothing, 1 TEXFLUSH, 2 another texture address and TEXFLUSH, 3 that and a CLUT load,
 * 4 TEXSYNC, 5 a blend state change; a[1]: format */
static uint32_t gt2_switches(const uint32_t *a, uint32_t passes)
{
    static const uint32_t tile[3] = {16u, 16u, 16u};
    const uint32_t vtype = GT2_THROUGH | GT2_P16 | GT2_T16, at = GT2_PHYS(s_gt2.vtx), tex = GT2_PHYS(s_gt2.tex);
    if (!gt2_pack(vtype, gt2_at_tile, tile, 256u)) return 0;
    gt2_texture(a[1], 6u, 6u, 0u, 0u, 0u);
    gt2_w(0x12u, vtype); gt2_w(0x10u, at >> 8 & 0x000f0000u); gt2_w(0x01u, at);
    for (uint32_t i = 0; i < 128u * passes; i++) {
        if (i % 128u == 0u) gt2_w(0x01u, at);
        if (a[0] == 2u || a[0] == 3u) gt2_w(0xa0u, tex + (i & 15u) * 0x4000u);
        if (a[0] == 3u) gt2_w(0xc4u, 32u);
        if (a[0] >= 1u && a[0] <= 3u) gt2_w(0xcbu, 0);
        if (a[0] == 4u) gt2_w(0xccu, 0);
        if (a[0] == 5u) { gt2_w(0x21u, i & 1u); gt2_w(0xdfu, i & 1u ? 0x32u : 0xa2u); }
        gt2_w(0x04u, 6u << 16 | 2u);
    }
    return 128u * passes;
}

/* Right triangles of a[0] x a[0] pixels in a grid, transformed. */
static void gt2_at_right(const uint32_t *a, uint32_t i, float *p)
{
    const uint32_t cols = 480u / a[0], k = i / 3u;
    const float x = (float)((k % cols + (i % 3u == 1u)) * a[0]), y = (float)((k / cols % (256u / a[0]) + (i % 3u == 2u)) * a[0]);
    p[0] = x / 240.0f - 1.0f; p[1] = 1.0f - y / 128.0f;
    p[2] = x / 512.0f; p[3] = y / 512.0f;
}

/* a[0]: size, a[1]: textured, a[2]: more state (1 blend and depth) */
static uint32_t gt2_triangles(const uint32_t *a, uint32_t passes)
{
    const uint32_t vtype = GT2_PF | GT2_C8888 | (a[1] ? GT2_TF : 0u);
    if (!gt2_pack(vtype, gt2_at_right, a, 384u)) return 0;
    if (a[1]) gt2_texture(5u, 9u, 9u, 1u, 0x101u, 0u);
    if (a[2]) { gt2_w(0x21u, 1); gt2_w(0x23u, 1); gt2_w(0xe7u, 0); }
    gt2_prims(3u, vtype, 384u, passes);
    return passes * 128u;
}

/* a[0], a[1]: source and target, 1 eDRAM; a[2]: 1 for 32-bit texels; a[3], a[4]: columns and rows */
static uint32_t gt2_transfers(const uint32_t *a, uint32_t passes)
{
    const uint32_t ram = GT2_PHYS(s_gt2.tex), src = a[0] ? 0x04000000u : ram, dst = a[1] ? 0x04100000u : ram + 0x80000u;
    gt2_w(0xb2u, src & 0x00fffff0u); gt2_w(0xb3u, (src >> 8 & 0x00ff0000u) | 512u);
    gt2_w(0xb4u, dst & 0x00fffff0u); gt2_w(0xb5u, (dst >> 8 & 0x00ff0000u) | 512u);
    gt2_w(0xebu, 0); gt2_w(0xecu, 0); gt2_w(0xeeu, (a[3] - 1u) | (a[4] - 1u) << 10);
    for (uint32_t i = 0; i < passes; i++) gt2_w(0xeau, a[2]);
    return passes * a[3] * a[4] * (a[2] ? 4u : 2u);
}

static int gt2_run_misc(void)
{
    static const char *const sw[6] = {"none", "flush", "tex", "tex-clut", "sync", "blend"};
    static const uint8_t block[6] = {1, 2, 4, 8, 16, 32}, size[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    static const uint16_t rect[6][2] = {{4, 128}, {16, 128}, {64, 128}, {256, 128}, {512, 128}, {512, 16}};
    char name[28];
    int ok = 1;
    for (uint32_t i = 0; i < 12u && ok; i++) {
        const uint32_t a[2] = {i < 6u ? 3u : 0u, block[i % 6u]};
        snprintf(name, sizeof(name), "clut%s-%u", i < 6u ? "32" : "16", (unsigned int)a[1]);
        ok = gt2_cell(name, GT2_ENTRY, gt2_cluts, a, 16u);
    }
    for (uint32_t i = 0; i < 12u && ok; i++) {
        const uint32_t a[2] = {i / 2u, i & 1u ? 5u : 3u};
        snprintf(name, sizeof(name), "sw-%s-%s", sw[i / 2u], i & 1u ? "t8" : "8888");
        ok = gt2_cell(name, GT2_PRIM, gt2_switches, a, 2u);
    }
    for (uint32_t i = 0; i < 24u && ok; i++) {
        const uint32_t a[3] = {size[i % 8u], i / 8u >= 1u, i / 8u == 2u};
        snprintf(name, sizeof(name), "tri%s-%u", i < 8u ? "" : i < 16u ? "-tex" : "-tex-bz", (unsigned int)a[0]);
        ok = gt2_cell(name, GT2_PRIM, gt2_triangles, a, a[0] >= 64u ? 1u : 4u);
    }
    for (uint32_t i = 0; i < 48u && ok; i++) {      /* eDRAM to eDRAM, RAM to eDRAM, eDRAM to RAM, RAM to RAM */
        const uint32_t d = i / 12u, r = i % 12u / 2u;
        const uint32_t a[5] = {d == 0u || d == 2u, d < 2u, i & 1u, rect[r][0], rect[r][1]};
        snprintf(name, sizeof(name), "x%c%c-%u-%ux%u", a[0] ? 'v' : 'r', a[1] ? 'v' : 'r', i & 1u ? 32u : 16u, (unsigned int)a[3],
                 (unsigned int)a[4]);
        ok = gt2_cell(name, GT2_BYTE, gt2_transfers, a, a[3] * a[4] <= 8192u ? 24u : 2u);
    }
    return ok;
}
#endif

static int gt2_run(void)
{
#if PSP_ORACLE_CASE == GE_CASE_TIME_FILL
    return gt2_run_fill();
#elif PSP_ORACLE_CASE == GE_CASE_TIME_THROUGH
    return gt2_run_through();
#elif PSP_ORACLE_CASE == GE_CASE_TIME_TEXTURE
    return gt2_run_texture();
#elif PSP_ORACLE_CASE == GE_CASE_TIME_VERTEX
    return gt2_run_vertex();
#elif PSP_ORACLE_CASE == GE_CASE_TIME_MISC
    return gt2_run_misc();
#else
    return gt2_run_fill() && gt2_run_through() && gt2_run_texture() && gt2_run_vertex() && gt2_run_misc();
#endif
}

static int hle_run(void)
{
    const uint32_t refusal = gs_scanout_refusal();
    if (refusal != 0u) {            /* nothing is touched: every record is SKIP */
        static const uint32_t none[5];
        s_gt2_stop = refusal;
        hle_record("setup", "SKIP", refusal, none, 5);
        (void)gt2_run();
        hle_record("clocks-back", "SKIP", refusal, NULL, 0);
        return 1;
    }
    const int cpu = scePowerGetCpuClockFrequencyInt(), bus = scePowerGetBusClockFrequencyInt();
    hle_step("setup");
    const int set = scePowerSetClockFrequency(222, 222, 111);
    s_gt2_bus = (uint32_t)scePowerGetBusClockFrequencyInt();
    const uint32_t out[5] = {(uint32_t)cpu, (uint32_t)bus, (uint32_t)set, (uint32_t)scePowerGetCpuClockFrequencyInt(), s_gt2_bus};
    hle_record("setup", set >= 0 && s_gt2_bus == 111u ? "PASS" : "FAIL", 0u, out, 5);
    for (uint32_t i = 0; i < 512u * 512u; i++) s_gt2.tex[i] = i * 2654435761u;
    for (uint32_t i = 0; i < 1024u; i++) s_gt2.clut[i] = 0xff000000u | i * 0x010203u;
    s_gt2_started = sceKernelGetSystemTimeLow();
    (void)gt2_run();
    const int back = scePowerSetClockFrequency(cpu, cpu, bus);
    hle_record("clocks-back", back >= 0 ? "PASS" : "FAIL", (uint32_t)back, NULL, 0);
    return 1;
}

#endif /* GE_CASE_TIME_* */

/* ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    s_hle_main_thread = sceKernelGetThreadId();
    hle_begin();
    const int ok = hle_run();
    hle_finish(ok);
    hle_park_until_stop();
    return 0;
}
