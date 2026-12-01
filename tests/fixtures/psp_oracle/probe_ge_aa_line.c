// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// CASE=ge-aa-line (PSP-GE-AALINE-001, #3325): what the GE does to a line drawn with line
// antialiasing on (command 0x25), one PRX and one launch for every cell:
//   1. coverage: the alpha an antialiased line pixel gets, and how it meets the configured
//      blend, alpha test and vertex alpha;
//   2. texture: where an antialiased TEXTURED line takes its texel from (the interpolated
//      vertex UVs, or the pixel's own position), under nearest and bilinear filtering, with a
//      texture in main RAM and with the texture bound to the framebuffer being drawn (the
//      state Dead or Alive Paradise's line pass uses: #3325's diagnosis).
//
// Every cell is one raw display list of project-written command words (no libpspgu, no game
// data) that draws one line (or one line strip) into a 512-wide framebuffer at VRAM offset
// 0x110000. Before each cell the CPU fills that framebuffer with a known, position-encoding
// pattern, so a texel read at the pixel's own position, one read at the vertex UVs and one
// read anywhere else give different values at every pixel:
//
//   8888 framebuffer, rows 0..63:  R = (2x + 1) & 0xff, G = 0xa0 + y, B = 0x3c, A = 0x5a
//                                  (never grey: R is odd and R = G = B cannot hold)
//   5551 framebuffer, rows 0..63:  r = x & 31, g = y & 31, b = ((x >> 5) & 15) | ((y >> 5) << 4),
//                                  a = 1 (x 0..511 and y 0..63 each read back exactly)
//   everything else in the block:  0x5a5a5a5a
//
// The RAM textures (8888, texel (u, v)):
//   u512  512x64:  R = u & 0xff, G = 0xff when u & 2, B = 0xff when u & 1, A = 0xff
//   v512  512x64:  R = v,        G = 0xff when v & 2, B = 0xff when v & 1, A = 0xff
//   u256  256x32:  R = u,        G = 0xff when u & 2, B = 0xff when u & 1, A = 0xff
//   white   8x8:   every texel 0xffffffff
// Under nearest filtering R names the texel's column (u512, u256) or row (v512). Under bilinear
// filtering between texels i and i + 1, G and B are the weights of the texels with bit 1 and
// bit 0 set: together they give i mod 4 and the fraction to 1/255, and R gives i to within one,
// so the sample position along that axis is read to a fraction of a texel. The "self" texture
// is the 5551 framebuffer itself (VRAM 0x04110000, buffer width 512, 512x512, clamp), as the
// game binds it.
//
// Vertex UVs never equal the pixel position: in texels u = x + 128.25 and v = V - y (V is
// 64.25 for the 64-row textures and the framebuffer, 32.25 for u256), so an interpolated-UV
// read lands 128 columns right of the pixel and mirrored in y. Transform-mode cells give the
// same UVs normalised by the texture size.
//
// Geometry (drawing coordinates, in sixteenths of a pixel so no float-to-subpixel rounding is
// in question): h, v, sh (shallow), st (steep), d45, rev (sh reversed) and strip (a five-vertex
// line strip); for #3340's end-pixel rule py14, py13, py15, px14, ny2, nx2 and pyb (lines whose last
// major-axis pixel is their end vertex's own pixel, by direction and end fraction; pyb's first pixel
// centre lies before its start), strip-r (strip reversed) and strip2; and for #3325 the short
// lines s1..s9, the short-segment strips sk1 and sk2, and the zero-length s0, last. All lie inside the
// 16x16 read-back window x 34..49, y 4..19. Through-mode cells give
// these positions as they are (offset 0). Transform-mode cells use identity world, view and
// projection matrices, the viewport scale 256 and centre 2048 in x and y and the screen offset
// 1792 in both, so the vertex x = (X - 256) / 256 lands at drawing X exactly, z = 0, w = 1.
//
// The stencil "marker": with it on, the stencil test is on (ALWAYS) and a pass REPLACEs the
// stencil with 0xc3 (8888) or 0 (5551). The alpha byte (bit) of an 8888 (5551) pixel is its
// stencil and is otherwise kept, so a drawn pixel reads alpha 0xc3 (bit 0) and an undrawn one
// keeps the pattern's 0x5a (bit 1), whatever its colour. The coverage readout: blend source
// factor SRC_ALPHA, destination factor FIX with 0, source colour white, so the written colour is
// the fragment's alpha in every channel (the PSP's blend product floor((2v + 1)(2f + 1) / 1024)
// with v = 255 is f for f 0..255, PSP-GE-RASTER-001).
//
// Records: `display-check` (9 words: the sceDisplayGetFrameBuf result, address, width and
// format, the address's VRAM offset, the display's byte span, refuse | overlap << 1, whether the
// GE idled, the idle polls) and `edram` (2 words); when either is
// SKIP every later record is SKIP with the same word count. Then per draw (family, then
// geometry, in table order) `<family>-<geom>-draw` (46 words: qid, the probe's own list's last
// peek, the whole GE's sceGeDrawSync(1), elapsed us, how the wait ended, the sceGeBreak(1)
// result, the list length in words and the vertex count; the last word the list wrote for each
// command of k_gal_state_cmds; then vertex 0's and vertex 1's u, v, x, y float bits, the vertex
// colour and the window origin) and `<family>-<geom>-w0`..`-w7` (32 words each: window rows
// 2k and 2k + 1, 16 pixels each, raw; 5551 pixels zero-extended). After the last draw
// `vram-restore` (2 words). The three `rep-` families repeat earlier draws at the end of the
// run, so a host can check the launch against itself.
//
// Safety: the lists use no SIGNAL, JUMP, CALL or RET; every GE wait is bounded and decided by
// the probe's own list (sceGeBreak(1) only after its deadline; after a reset that leaves the GE
// busy every later draw is SKIP); each list is queued with a GE context. The XMB keeps live
// data in the block 0x110000..0x13ffff (#3343: the 2026-11-30 launch in XMB context faulted the
// XMB's graphics thread on a word of the fill pattern, and the console froze later), so saving
// and restoring the block does not make an XMB launch safe. The probe therefore draws only when
// sceDisplayGetFrameBuf reports no framebuffer (result >= 0 and a null address: standalone
// PSPLink after a soft reset, this project's game context, as PSP-CPU-TIMING-001 recorded) and
// the GE idles and the eDRAM is at 0x04000000; any scanout, an unreadable display, a busy GE or
// another eDRAM address makes every later record SKIP. It saves the block, writes only that
// block (the GE writes only the colour
// rows 0..63; depth test and depth writes stay off), its own RAM and its host0 log, and
// restores the block at the end. GE reads (textures) stay in the probe's RAM and, for the
// 512x512 5551 "self" texture, in VRAM 0x110000..0x18ffff; every UV and pixel position the
// cells use lies in its first 64 rows (0x110000..0x11ffff).

#include <pspkernel.h>
#include <pspthreadman.h>
#include <pspiofilemgr.h>
#include <pspiofilemgr_fcntl.h>
#include <pspge.h>
#include <pspdisplay.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

PSP_MODULE_INFO("PSP_HLE_MEASURE", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
PSP_HEAP_SIZE_KB(64);

#ifndef PROBE_BUILD_COMMIT
#error PROBE_BUILD_COMMIT is required
#endif

#define GE_CASE_AA_LINE 194

#if PSP_ORACLE_CASE == GE_CASE_AA_LINE
#define HLE_CAMPAIGN_ID "ge-aa-line"
#define HLE_TEST_ID "PSP-GE-AALINE-001"
#define HLE_LOG "host0:/ge_aa_line_log.txt"
#else
#error probe_ge_aa_line.c has no case for this PSP_ORACLE_CASE
#endif
#define HLE_DONE_ID HLE_CAMPAIGN_ID "-done"

#include "probe_hle_harness.h"   /* writer, round trip and module lifecycle */

int module_stop(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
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
    if (sceKernelDeleteThread(main_thread) < 0) {
        return 1;
    }
    s_hle_main_thread = -1;
    return 0;
}

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == GE_CASE_AA_LINE

#define GAL_FB_OFFSET 0x00110000u   /* VRAM-relative colour buffer, stride 512 */
#define GAL_ZB_OFFSET 0x00130000u   /* depth pointer inside the block; depth test and writes off */
#define GAL_BLOCK_BYTES 0x00030000u /* 0x110000..0x13ffff: saved first, restored last */
#define GAL_SAVE_WORDS (GAL_BLOCK_BYTES / 4u)
#define GAL_FBW 512u
#define GAL_ROWS 64u                /* pattern rows; drawing region and scissor y 0..63 */
#define GAL_ROWS8888 (GAL_BLOCK_BYTES / (GAL_FBW * 4u))
#define GAL_ROWS5551 (GAL_BLOCK_BYTES / (GAL_FBW * 2u))
#define GAL_WX 34u                  /* read-back window x 34..49, y 4..19 */
#define GAL_WY 4u
#define GAL_WSIDE 16u
#define GAL_WRECS 8u                /* window records, two rows each */
#define GAL_FILL 0x5a5a5a5au
#define GAL_MARK8888 0xc3u          /* stencil REPLACE reference of the 8888 marker */
#define GAL_LIST_WORDS 192u
#define GAL_VTX_MAX 5u              /* the strip's five vertices; the vertex buffer holds one draw */
#define GAL_VTX_WORDS 6u            /* u, v, colour, x, y, z */
#define GAL_DRAW_WORDS 46u
#define GAL_WAIT_POLLS 5000u        /* 5000 x 100 us: a half-second bound per list */
#define GAL_WAIT_POLL_US 100u
#define GAL_WAIT_DONE 0u
#define GAL_WAIT_FREED 1u
#define GAL_WAIT_DEADLINE 2u
#define GAL_WAIT_REJECTED 3u
#define GAL_WAIT_UNBUILT 4u         /* the list or vertex buffer would overflow: nothing queued */
#define GAL_SKIP_WEDGED 0xffffffffu
#define GAL_F24_1 0x3f8000u         /* 1.0 as a GE float24 */

enum { GAL_FB_5551 = 1, GAL_FB_8888 = 3 };
enum { GAL_T_NONE, GAL_T_U512, GAL_T_V512, GAL_T_U256, GAL_T_WHITE, GAL_T_SELF };
enum { GAL_F_RGB, GAL_F_RGBA, GAL_F_MOD };
enum { GAL_B_OFF, GAL_B_RD, GAL_B_SA, GAL_B_FIX };

#define GAL_G_H 0x01u
#define GAL_G_V 0x02u
#define GAL_G_SH 0x04u
#define GAL_G_ST 0x08u
#define GAL_G_D45 0x10u
#define GAL_G_REV 0x20u
#define GAL_G_STRIP 0x40u
#define GAL_G_LINES 0x3fu
/* #3340: lines whose last major pixel is their end vertex's own pixel, by
   direction and end fraction, one whose first pixel centre lies before its start, and two strips. */
#define GAL_G_RULE 0xff80u
/* #3325: short lines and strips of short segments (the game's lines are mostly under
   3 px), a zero-length line last. */
#define GAL_G_SHORT 0x0fff0000u

/* One line or strip, in drawing coordinates (sixteenths of a pixel). */
struct gal_geom {
    const char *name;
    uint32_t n;
    float p[GAL_VTX_MAX][2];
};
#define GAL_GEOM_COUNT 28u
static const struct gal_geom gal_geoms[GAL_GEOM_COUNT] = {
    {"h", 2u, {{36.25f, 12.3125f}, {47.75f, 12.3125f}}},
    {"v", 2u, {{40.6875f, 6.25f}, {40.6875f, 17.75f}}},
    {"sh", 2u, {{36.125f, 9.5625f}, {47.6875f, 13.375f}}},
    {"st", 2u, {{38.375f, 6.1875f}, {42.0625f, 17.8125f}}},
    {"d45", 2u, {{36.3125f, 6.3125f}, {47.3125f, 17.3125f}}},
    {"rev", 2u, {{47.6875f, 13.375f}, {36.125f, 9.5625f}}},
    {"strip", 5u, {{36.5f, 16.25f}, {40.25f, 7.5f}, {44.75f, 15.875f}, {47.5f, 6.75f},
                   {38.0625f, 11.4375f}}},
    {"py14", 2u, {{40.3125f, 6.25f}, {41.3125f, 15.875f}}},
    {"py13", 2u, {{38.3125f, 6.25f}, {39.3125f, 16.8125f}}},
    {"py15", 2u, {{42.3125f, 5.25f}, {43.3125f, 17.9375f}}},
    {"px14", 2u, {{36.25f, 10.3125f}, {46.875f, 11.3125f}}},
    {"ny2", 2u, {{44.3125f, 17.75f}, {45.3125f, 7.125f}}},
    {"nx2", 2u, {{47.75f, 14.3125f}, {38.125f, 15.3125f}}},
    {"pyb", 2u, {{37.3125f, 6.75f}, {38.3125f, 13.25f}}},
    {"strip-r", 5u, {{38.0625f, 11.4375f}, {47.5f, 6.75f}, {44.75f, 15.875f}, {40.25f, 7.5f},
                     {36.5f, 16.25f}}},
    {"strip2", 4u, {{36.25f, 6.25f}, {39.3125f, 15.875f}, {47.875f, 17.3125f}, {44.3125f, 7.125f}}},
    {"s1", 2u, {{40.3125f, 10.3125f}, {40.5625f, 10.4375f}}},
    {"s2", 2u, {{40.3125f, 10.3125f}, {40.8125f, 10.5f}}},
    {"s3", 2u, {{40.3125f, 10.3125f}, {41.0625f, 10.625f}}},
    {"s4", 2u, {{40.3125f, 10.3125f}, {41.3125f, 10.5625f}}},
    {"s5", 2u, {{40.6875f, 10.3125f}, {42.1875f, 10.75f}}},
    {"s6", 2u, {{40.4375f, 10.4375f}, {42.4375f, 11.1875f}}},
    {"s7", 2u, {{40.125f, 10.125f}, {42.625f, 11.375f}}},
    {"s8", 2u, {{40.3125f, 10.3125f}, {40.6875f, 11.5625f}}},
    {"s9", 2u, {{40.6875f, 11.5625f}, {40.3125f, 10.3125f}}},
    {"sk1", 5u, {{36.25f, 12.25f}, {37.75f, 12.875f}, {39.0625f, 11.6875f}, {40.5f, 12.5f}, {41.25f, 13.875f}}},
    {"sk2", 5u, {{44.25f, 8.25f}, {44.8125f, 8.5f}, {45.25f, 8.9375f}, {45.5f, 9.625f}, {45.9375f, 10.0f}}},
    {"s0", 2u, {{40.3125f, 10.3125f}, {40.3125f, 10.3125f}}},
};
_Static_assert(sizeof(gal_geoms) / sizeof(gal_geoms[0]) == GAL_GEOM_COUNT, "GAL_GEOM_COUNT");

/* One family of cells: the state, then the geometries it is drawn with. */
struct gal_family {
    const char *name;
    uint8_t xf;     /* transform mode (else through mode) */
    uint8_t fb;     /* GAL_FB_8888 or GAL_FB_5551 */
    uint8_t tex;    /* GAL_T_* */
    uint8_t lin;    /* bilinear minification and magnification (else nearest) */
    uint8_t tfunc;  /* GAL_F_RGB: REPLACE, RGB; GAL_F_RGBA: REPLACE, RGBA; GAL_F_MOD: MODULATE, RGBA */
    uint8_t blend;  /* GAL_B_OFF; GAL_B_RD: SRC_ALPHA, FIX 0; GAL_B_SA: SRC_ALPHA, 1 - SRC_ALPHA;
                       GAL_B_FIX: FIX 0xffffff, FIX 0 */
    uint8_t aa;     /* line antialiasing (0x25) */
    uint8_t va;     /* vertex alpha; the vertex colour is white */
    uint8_t atest;  /* alpha test GREATER 0 (else ALWAYS) */
    uint8_t dither; /* dithering with the 4x4 matrix of gal_build */
    uint8_t mark;   /* the stencil marker */
    uint32_t geoms; /* GAL_G_* */
};
#define GAL_FAMILY_COUNT 37u
static const struct gal_family gal_families[GAL_FAMILY_COUNT] = {
    /* Coverage: untextured, through mode, 8888, white vertices, the marker on. (c-rd, c-sa,
       n-rd, t-u512-n, gm and s-off-n also draw the strip, for its
       vertex pixels: drawn set, coverage, texel source and a double draw at a shared vertex.) */
    {"c-rd", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 1, 255, 0, 0, 1, GAL_G_LINES | GAL_G_STRIP | GAL_G_RULE | GAL_G_SHORT},
    {"c-rd-a64", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 1, 64, 0, 0, 1, GAL_G_LINES},
    {"c-rd-a0", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 1, 0, 0, 0, 1, GAL_G_LINES},
    {"c-off", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"c-sa", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_SA, 1, 255, 0, 0, 1, GAL_G_LINES | GAL_G_STRIP | GAL_G_RULE | GAL_G_SHORT},
    {"c-fix", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_FIX, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"n-rd", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 0, 255, 0, 0, 1, GAL_G_LINES | GAL_G_STRIP},
    {"n-sa", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_SA, 0, 255, 0, 0, 1, GAL_G_LINES},
    {"c-rd-gt", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 1, 255, 1, 0, 1, GAL_G_LINES},
    {"xc-rd", 1, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"c-sa-5551", 0, GAL_FB_5551, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_SA, 1, 255, 0, 0, 1, GAL_G_LINES},
    /* Texel source: RAM textures, REPLACE RGB, blend off, 8888, the marker on. */
    {"t-u512-n", 0, GAL_FB_8888, GAL_T_U512, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES | GAL_G_STRIP},
    {"t-u512-l", 0, GAL_FB_8888, GAL_T_U512, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"t-v512-n", 0, GAL_FB_8888, GAL_T_V512, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"t-v512-l", 0, GAL_FB_8888, GAL_T_V512, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"tn-u512-n", 0, GAL_FB_8888, GAL_T_U512, 0, GAL_F_RGB, GAL_B_OFF, 0, 255, 0, 0, 1, GAL_G_LINES},
    {"t-u256-n", 0, GAL_FB_8888, GAL_T_U256, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"t-u256-l", 0, GAL_FB_8888, GAL_T_U256, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"xt-u512-n", 1, GAL_FB_8888, GAL_T_U512, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"xt-u512-l", 1, GAL_FB_8888, GAL_T_U512, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"xt-v512-l", 1, GAL_FB_8888, GAL_T_V512, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"xtn-u512-n", 1, GAL_FB_8888, GAL_T_U512, 0, GAL_F_RGB, GAL_B_OFF, 0, 255, 0, 0, 1, GAL_G_LINES},
    {"xt-u256-l", 1, GAL_FB_8888, GAL_T_U256, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    /* Coverage against the texture function: a white texture, the coverage readout. */
    {"a-rgba", 0, GAL_FB_8888, GAL_T_WHITE, 0, GAL_F_RGBA, GAL_B_RD, 1, 255, 0, 0, 1,
     GAL_G_SH | GAL_G_D45},
    {"a-rgb", 0, GAL_FB_8888, GAL_T_WHITE, 0, GAL_F_RGB, GAL_B_RD, 1, 255, 0, 0, 1,
     GAL_G_SH | GAL_G_D45},
    {"a-mod", 0, GAL_FB_8888, GAL_T_WHITE, 0, GAL_F_MOD, GAL_B_RD, 1, 255, 0, 0, 1,
     GAL_G_SH | GAL_G_D45},
    /* The game's state (#3325): transform mode, 5551, texture = the framebuffer (512 wide,
       clamp, nearest), REPLACE RGB, SRC_ALPHA over 1 - SRC_ALPHA, alpha test GREATER 0,
       dithering on, antialiasing on; then controls around it. */
    {"g", 1, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_SA, 1, 255, 1, 1, 0,
     GAL_G_LINES | GAL_G_STRIP},
    {"gn", 1, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_SA, 0, 255, 1, 1, 0, GAL_G_LINES},
    {"gm", 1, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_SA, 1, 255, 1, 1, 1, GAL_G_LINES | GAL_G_STRIP},
    {"gd0", 1, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_SA, 1, 255, 1, 0, 0, GAL_G_LINES},
    {"s-off-n", 1, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES | GAL_G_STRIP},
    {"s-off-l", 1, GAL_FB_5551, GAL_T_SELF, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    {"st-off-n", 0, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1, GAL_G_LINES},
    /* No antialiasing, vertex alpha 64, SRC_ALPHA over 1 - SRC_ALPHA, so a pixel drawn twice
       shows without coverage. */
    {"n-sa-a64", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_SA, 0, 64, 0, 0, 1,
     GAL_G_STRIP | GAL_G_RULE | GAL_G_SHORT},
    /* Repeats of earlier draws, last: the launch checked against itself. */
    {"rep-c-rd", 0, GAL_FB_8888, GAL_T_NONE, 0, GAL_F_RGB, GAL_B_RD, 1, 255, 0, 0, 1, GAL_G_SH},
    {"rep-t-u512-l", 0, GAL_FB_8888, GAL_T_U512, 1, GAL_F_RGB, GAL_B_OFF, 1, 255, 0, 0, 1,
     GAL_G_D45},
    {"rep-g", 1, GAL_FB_5551, GAL_T_SELF, 0, GAL_F_RGB, GAL_B_SA, 1, 255, 1, 1, 0, GAL_G_SH},
};
_Static_assert(sizeof(gal_families) / sizeof(gal_families[0]) == GAL_FAMILY_COUNT,
               "GAL_FAMILY_COUNT");

/* The commands whose last word each `-draw` record carries, in record order. */
#define GAL_STATE_COUNT 28u
static const uint8_t k_gal_state_cmds[GAL_STATE_COUNT] = {
    0x12u, 0x04u, 0x25u, 0xd2u, 0x1eu, 0xc3u, 0xc6u, 0xc9u, 0x21u, 0xdfu, 0xe0u, 0xe1u, 0x22u, 0xdbu,
    0x20u, 0xe2u, 0xe3u, 0xe4u, 0xe5u, 0x24u, 0xdcu, 0xddu, 0xa0u, 0xa8u, 0xb8u, 0x50u, 0x4cu, 0x4du,
};

#define GAL_TU512_W 512u
#define GAL_TU512_H 64u
#define GAL_TU256_W 256u
#define GAL_TU256_H 32u
#define GAL_TWHITE_SIDE 8u
static uint32_t s_gal_tu512[GAL_TU512_W * GAL_TU512_H] __attribute__((aligned(64)));
static uint32_t s_gal_tv512[GAL_TU512_W * GAL_TU512_H] __attribute__((aligned(64)));
static uint32_t s_gal_tu256[GAL_TU256_W * GAL_TU256_H] __attribute__((aligned(64)));
static uint32_t s_gal_twhite[GAL_TWHITE_SIDE * GAL_TWHITE_SIDE] __attribute__((aligned(64)));
static uint32_t s_gal_vtx[GAL_VTX_MAX * GAL_VTX_WORDS] __attribute__((aligned(64)));
static uint32_t s_gal_list[GAL_LIST_WORDS] __attribute__((aligned(64)));
static PspGeContext s_gal_ctx __attribute__((aligned(64)));
static uint32_t s_gal_save[GAL_SAVE_WORDS];
static uint32_t s_gal_shadow[256];      /* the last word the list wrote for each command */
static uint32_t s_gal_out[GAL_DRAW_WORDS];
static volatile uint32_t *s_gal_vram;   /* plain uncached mirror of the block */
static uint32_t s_gal_vtx_phys;
static uint32_t s_gal_n;                /* list words built */
static uint32_t s_gal_nv;               /* vertices built */
static int s_gal_overflow;
static int s_gal_skip;                  /* records are SKIP with s_gal_skip_result; no VRAM read */
static uint32_t s_gal_skip_result;

static uint32_t gal_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t gal_f24(float f)
{
    return gal_fbits(f) >> 8;
}

static uint32_t gal_phys(const void *p)
{
    return (uint32_t)(uintptr_t)p & 0x0fffffffu;
}

static void gal_w(uint32_t cmd, uint32_t data)
{
    if (s_gal_n >= GAL_LIST_WORDS) {
        s_gal_overflow = 1;
        return;
    }
    const uint32_t word = (cmd << 24) | (data & 0x00ffffffu);
    s_gal_list[s_gal_n++] = word;
    s_gal_shadow[cmd & 0xffu] = word;
}

/* The RAM textures (see the header). */
static void gal_textures(void)
{
    for (uint32_t v = 0; v < GAL_TU512_H; v++) {
        for (uint32_t u = 0; u < GAL_TU512_W; u++) {
            s_gal_tu512[v * GAL_TU512_W + u] = 0xff000000u | ((u & 1u) ? 0x00ff0000u : 0u) |
                                               ((u & 2u) ? 0x0000ff00u : 0u) | (u & 0xffu);
            s_gal_tv512[v * GAL_TU512_W + u] = 0xff000000u | ((v & 1u) ? 0x00ff0000u : 0u) |
                                               ((v & 2u) ? 0x0000ff00u : 0u) | v;
        }
    }
    for (uint32_t v = 0; v < GAL_TU256_H; v++) {
        for (uint32_t u = 0; u < GAL_TU256_W; u++) {
            s_gal_tu256[v * GAL_TU256_W + u] = 0xff000000u | ((u & 1u) ? 0x00ff0000u : 0u) |
                                               ((u & 2u) ? 0x0000ff00u : 0u) | u;
        }
    }
    for (uint32_t i = 0; i < GAL_TWHITE_SIDE * GAL_TWHITE_SIDE; i++) {
        s_gal_twhite[i] = 0xffffffffu;
    }
}

/* The framebuffer pattern of format fb over the whole block (see the header). */
static void gal_fill(uint32_t fb)
{
    if (fb == GAL_FB_8888) {
        for (uint32_t y = 0; y < GAL_ROWS8888; y++) {
            for (uint32_t x = 0; x < GAL_FBW; x++) {
                s_gal_vram[y * GAL_FBW + x] =
                    y < GAL_ROWS ? 0x5a3c0000u | ((0xa0u + y) << 8) | ((2u * x + 1u) & 0xffu)
                                 : GAL_FILL;
            }
        }
    } else {
        for (uint32_t y = 0; y < GAL_ROWS5551; y++) {
            for (uint32_t x = 0; x < GAL_FBW; x += 2u) {
                uint32_t pair = GAL_FILL;
                if (y < GAL_ROWS) {
                    const uint32_t b = ((y >> 5) & 1u) << 4;
                    const uint32_t p0 = 0x8000u | ((b | ((x >> 5) & 15u)) << 10) |
                                        ((y & 31u) << 5) | (x & 31u);
                    const uint32_t p1 = 0x8000u | ((b | (((x + 1u) >> 5) & 15u)) << 10) |
                                        ((y & 31u) << 5) | ((x + 1u) & 31u);
                    pair = p0 | (p1 << 16);
                }
                s_gal_vram[(y * GAL_FBW + x) / 2u] = pair;
            }
        }
    }
    __asm__ volatile("sync" ::: "memory");
}

/* Texture t's size (log2), buffer width, address and UV base (see the header). */
struct gal_tex_desc {
    uint32_t wl, hl, bufw, addr;
    float vbase;
};

static struct gal_tex_desc gal_tex_desc(uint32_t t)
{
    struct gal_tex_desc d = {9u, 6u, GAL_TU512_W, 0u, 64.25f};
    switch (t) {
    case GAL_T_U512:
        d.addr = gal_phys(s_gal_tu512);
        break;
    case GAL_T_V512:
        d.addr = gal_phys(s_gal_tv512);
        break;
    case GAL_T_U256:
        d.wl = 8u;
        d.hl = 5u;
        d.bufw = GAL_TU256_W;
        d.addr = gal_phys(s_gal_tu256);
        d.vbase = 32.25f;
        break;
    case GAL_T_WHITE:
        d.wl = 3u;
        d.hl = 3u;
        d.bufw = GAL_TWHITE_SIDE;
        d.addr = gal_phys(s_gal_twhite);
        break;
    default: /* GAL_T_SELF: the framebuffer, as the game binds it */
        d.hl = 9u;
        d.addr = 0x04000000u | GAL_FB_OFFSET;
        break;
    }
    return d;
}

/* The draw's vertices: UV mapping u = x + 128.25, v = vbase - y in texels (normalised in
   transform mode), white with the family's alpha. */
static void gal_vertices(const struct gal_family *f, const struct gal_geom *g)
{
    const struct gal_tex_desc d = gal_tex_desc(f->tex);
    const float tw = (float)(1u << d.wl);
    const float th = (float)(1u << d.hl);
    if (g->n > GAL_VTX_MAX) {
        s_gal_overflow = 1;
        return;
    }
    for (uint32_t k = 0; k < GAL_VTX_MAX; k++) {
        if (k >= g->n) {
            break;
        }
        const float x = g->p[k][0];
        const float y = g->p[k][1];
        float u = f->tex == GAL_T_WHITE ? 2.0f : x + 128.25f;
        float v = f->tex == GAL_T_WHITE ? 2.0f : d.vbase - y;
        float px = x;
        float py = y;
        if (f->xf) {
            u = u / tw;
            v = v / th;
            px = (x - 256.0f) / 256.0f;
            py = (y - 256.0f) / 256.0f;
        }
        uint32_t *o = s_gal_vtx + k * GAL_VTX_WORDS;
        o[0] = gal_fbits(u);
        o[1] = gal_fbits(v);
        o[2] = ((uint32_t)f->va << 24) | 0x00ffffffu;
        o[3] = gal_fbits(px);
        o[4] = gal_fbits(py);
        o[5] = gal_fbits(0.0f);
    }
    s_gal_nv = g->n;
}

/* The draw's display list. Every state the draw reads is set. */
static void gal_build(const struct gal_family *f, const struct gal_geom *g)
{
    static const uint8_t off_units[7] = {0x17u, 0x1cu, 0x1du, 0x1fu, 0x23u, 0x27u, 0x28u};
    s_gal_n = 0u;
    s_gal_nv = 0u;
    s_gal_overflow = 0;
    memset(s_gal_shadow, 0, sizeof(s_gal_shadow));
    /* One BASE word serves the VADDR: the vertex buffer must not cross a 16 MiB boundary. */
    if (((s_gal_vtx_phys ^ (s_gal_vtx_phys + (uint32_t)sizeof(s_gal_vtx))) & 0xff000000u) != 0u) {
        s_gal_overflow = 1;
        return;
    }
    gal_vertices(f, g);
    gal_w(0x10, (s_gal_vtx_phys >> 8) & 0x000f0000u);
    gal_w(0x9c, GAL_FB_OFFSET);
    gal_w(0x9d, GAL_FBW);
    gal_w(0xd2, f->fb);
    gal_w(0x9e, GAL_ZB_OFFSET);
    gal_w(0x9f, GAL_FBW);
    gal_w(0x15, 0);             /* drawing region and scissor x 0..511, y 0..63 */
    gal_w(0x16, 511u | ((GAL_ROWS - 1u) << 10));
    gal_w(0xd4, 0);
    gal_w(0xd5, 511u | ((GAL_ROWS - 1u) << 10));
    gal_w(0xd6, 0);             /* depth range 0..65535 */
    gal_w(0xd7, 0xffffu);
    for (uint32_t i = 0; i < 7u; i++) {
        gal_w(off_units[i], 0); /* lighting, clipping, culling, fog, depth test, colour test, logic */
    }
    gal_w(0x50, 1);             /* Gouraud shading, as the game */
    gal_w(0xd3, 0);             /* clear mode off */
    gal_w(0xe7, 1);             /* depth writes off */
    gal_w(0xe8, 0);             /* every colour and alpha bit written */
    gal_w(0xe9, 0);
    gal_w(0xd8, 1);             /* colour test ALWAYS */
    gal_w(0xd9, 0);
    gal_w(0xda, 0);
    gal_w(0xde, 1);             /* depth test ALWAYS */
    gal_w(0xe6, 3);             /* logic op COPY */
    gal_w(0xcf, 0);
    gal_w(0xcd, 0);
    gal_w(0xce, 0);
    gal_w(0x53, 0);             /* MATERIALUPDATE: the vertex colour is the only colour source */
    gal_w(0x55, 0xffffffu);
    gal_w(0x58, 0xffu);
    /* The per-fragment units this cell sets. */
    gal_w(0x22, f->atest);
    gal_w(0xdb, f->atest ? 0x00ff0006u : 0x00ff0001u);   /* GREATER 0, or ALWAYS */
    gal_w(0x20, f->dither);
    gal_w(0xe2, 0x1d0cu);       /* the 4x4 matrix -4 0 -3 1 / 2 -2 3 -1 / -3 1 -4 0 / 3 -1 2 -2 */
    gal_w(0xe3, 0xf3e2u);
    gal_w(0xe4, 0x0c1du);
    gal_w(0xe5, 0xe2f3u);
    gal_w(0x24, f->mark);
    gal_w(0xdc, 0x00ff0001u | (f->fb == GAL_FB_8888 ? GAL_MARK8888 << 8 : 0u));
    gal_w(0xdd, 0x00020000u);   /* KEEP, KEEP, REPLACE */
    gal_w(0x21, f->blend != GAL_B_OFF);
    gal_w(0xdf, f->blend == GAL_B_RD ? 0xa2u : f->blend == GAL_B_FIX ? 0xaau : 0x32u);
    gal_w(0xe0, f->blend == GAL_B_FIX ? 0xffffffu : 0u);
    gal_w(0xe1, 0);
    gal_w(0x25, f->aa);
    if (f->xf) {
        gal_w(0x3a, 0);         /* identity world, view and projection matrices */
        for (uint32_t i = 0; i < 12u; i++) {
            gal_w(0x3b, i % 4u == 0u ? GAL_F24_1 : 0u);
        }
        gal_w(0x3c, 0);
        for (uint32_t i = 0; i < 12u; i++) {
            gal_w(0x3d, i % 4u == 0u ? GAL_F24_1 : 0u);
        }
        gal_w(0x3e, 0);
        for (uint32_t i = 0; i < 16u; i++) {
            gal_w(0x3f, i % 5u == 0u ? GAL_F24_1 : 0u);
        }
        gal_w(0x42, gal_f24(256.0f));    /* viewport scale x, y, z */
        gal_w(0x43, gal_f24(256.0f));
        gal_w(0x44, 0);
        gal_w(0x45, gal_f24(2048.0f));   /* viewport centre x, y, z */
        gal_w(0x46, gal_f24(2048.0f));
        gal_w(0x47, 0);
        gal_w(0x4c, 1792u << 4);         /* screen offset 1792 */
        gal_w(0x4d, 1792u << 4);
    } else {
        gal_w(0x4c, 0);
        gal_w(0x4d, 0);
    }
    gal_w(0x1e, f->tex != GAL_T_NONE);
    if (f->tex != GAL_T_NONE) {
        const struct gal_tex_desc d = gal_tex_desc(f->tex);
        gal_w(0xc0, 0);         /* UV mapping */
        gal_w(0xc2, 0);         /* linear layout, one level */
        gal_w(0xc3, f->tex == GAL_T_SELF ? 1u : 3u);   /* 5551 or 8888 */
        gal_w(0xa0, d.addr & 0x00ffffffu);
        gal_w(0xa8, ((d.addr >> 8) & 0x000f0000u) | d.bufw);
        gal_w(0xb8, (d.hl << 8) | d.wl);
        gal_w(0xc6, f->lin ? 0x101u : 0u);
        gal_w(0xc7, 0x101u);    /* clamp u and v */
        gal_w(0xc8, 0);         /* level mode auto, bias 0 */
        gal_w(0xc9, f->tfunc == GAL_F_RGB ? 3u : f->tfunc == GAL_F_RGBA ? 0x103u : 0x100u);
        gal_w(0xca, 0);
        gal_w(0x48, GAL_F24_1); /* UV scale 1, offset 0 */
        gal_w(0x49, GAL_F24_1);
        gal_w(0x4a, 0);
        gal_w(0x4b, 0);
        gal_w(0xcb, 0);         /* texture flush */
    }
    gal_w(0x12, (f->xf ? 0u : 0x00800000u) | 0x19fu);   /* float UV, 8888 colour, float position */
    gal_w(0x01, s_gal_vtx_phys & 0x00ffffffu);
    gal_w(0x04, ((g->n > 2u ? 2u : 1u) << 16) | g->n); /* LINES (1), or LINE_STRIP (2) */
    gal_w(0x0f, 0);
    gal_w(0x0c, 0);
}

/* One record of the current draw: PASS with s_gal_out, or SKIP with zeros. */
static void gal_emit(const char *draw, const char *suffix, uint32_t count)
{
    static char row[64];
    snprintf(row, sizeof(row), "%s-%s", draw, suffix);
    if (s_gal_skip) {
        memset(s_gal_out, 0, sizeof(s_gal_out));
        hle_record(row, "SKIP", s_gal_skip_result, s_gal_out, count);
    } else {
        hle_record(row, "PASS", 0, s_gal_out, count);
    }
}

/* The eight window records: rows 2k and 2k + 1 of x 34..49, raw. */
static void gal_window(const char *draw, uint32_t fb)
{
    static char suffix[8];
    for (uint32_t k = 0; k < GAL_WRECS; k++) {
        memset(s_gal_out, 0, sizeof(s_gal_out));
        for (uint32_t i = 0; !s_gal_skip && i < 2u * GAL_WSIDE; i++) {
            const uint32_t y = GAL_WY + 2u * k + i / GAL_WSIDE;
            const uint32_t x = GAL_WX + i % GAL_WSIDE;
            s_gal_out[i] = fb == GAL_FB_8888 ? s_gal_vram[y * GAL_FBW + x]
                                             : ((volatile uint16_t *)s_gal_vram)[y * GAL_FBW + x];
        }
        snprintf(suffix, sizeof(suffix), "w%u", (unsigned)k);
        gal_emit(draw, suffix, 2u * GAL_WSIDE);
    }
}

/* Wait (bounded) for the probe's own list `qid`, as ge-depth-bounds' gdb_wait does. */
static int s_gal_list_state;

static uint32_t gal_wait(int qid)
{
    s_gal_list_state = qid;
    if (qid < 0) {
        return GAL_WAIT_REJECTED;
    }
    for (unsigned i = 0; i < GAL_WAIT_POLLS; i++) {
        s_gal_list_state = sceGeListSync(qid, 1);
        if (s_gal_list_state == PSP_GE_LIST_DONE) {
            return GAL_WAIT_DONE;
        }
        if ((uint32_t)s_gal_list_state == 0x80000100u) {
            return GAL_WAIT_FREED;
        }
        sceKernelDelayThread(GAL_WAIT_POLL_US);
    }
    return GAL_WAIT_DEADLINE;
}

/* The `-draw` record's state and geometry words (8..45) of the list just built. */
static void gal_describe(const struct gal_family *f)
{
    for (uint32_t i = 0; i < GAL_STATE_COUNT; i++) {
        s_gal_out[8u + i] = s_gal_shadow[k_gal_state_cmds[i]];
    }
    for (uint32_t i = 0; i < 2u; i++) {
        const uint32_t *v = s_gal_vtx + i * GAL_VTX_WORDS;
        s_gal_out[36u + 4u * i] = v[0];
        s_gal_out[37u + 4u * i] = v[1];
        s_gal_out[38u + 4u * i] = v[3];
        s_gal_out[39u + 4u * i] = v[4];
    }
    s_gal_out[44] = ((uint32_t)f->va << 24) | 0x00ffffffu;
    s_gal_out[45] = GAL_WX | (GAL_WY << 16);
}

/* One draw: fill the block, build the list, queue it with the GE context, wait (bounded),
   then the `-draw` record and the window. Returns 1 when a reset left the GE busy. */
static int gal_draw(const struct gal_family *f, const struct gal_geom *g)
{
    static char name[40];
    snprintf(name, sizeof(name), "%s-%s", f->name, g->name);
    hle_step(name);
    gal_fill(f->fb);
    gal_build(f, g);
    int qid = -1;
    uint32_t wait = GAL_WAIT_UNBUILT;
    uint32_t elapsed = 0u;
    int list_state = -1;
    int draw_state = -1;
    int reset_rc = 0;
    int wedged = 0;
    if (!s_gal_overflow) {
        PspGeListArgs args;
        memset(&args, 0, sizeof(args));
        args.size = sizeof(args);
        args.context = &s_gal_ctx;
        sceKernelDcacheWritebackAll();
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        qid = sceGeListEnQueue(s_gal_list, NULL, -1, &args);
        wait = gal_wait(qid);
        elapsed = sceKernelGetSystemTimeLow() - t0;
        list_state = s_gal_list_state;
        draw_state = sceGeDrawSync(1); /* the whole GE, for the record only */
        if (wait == GAL_WAIT_DEADLINE) {
            PspGeBreakParam param;
            memset(&param, 0, sizeof(param));
            reset_rc = sceGeBreak(1, &param);
            for (unsigned i = 0; i < GAL_WAIT_POLLS; i++) {
                draw_state = sceGeDrawSync(1);
                if (draw_state == PSP_GE_LIST_DONE) {
                    break;
                }
                sceKernelDelayThread(GAL_WAIT_POLL_US);
            }
            wedged = draw_state != PSP_GE_LIST_DONE;
        }
    }
    memset(s_gal_out, 0, sizeof(s_gal_out));
    const uint32_t head[8] = {(uint32_t)qid, (uint32_t)list_state, (uint32_t)draw_state,
                              elapsed, wait, (uint32_t)reset_rc, s_gal_n, s_gal_nv};
    memcpy(s_gal_out, head, sizeof(head));
    gal_describe(f);
    static char row[48];
    snprintf(row, sizeof(row), "%s-draw", name);
    const char *status = wait == GAL_WAIT_REJECTED || wait == GAL_WAIT_UNBUILT ? "FAIL"
                         : wait == GAL_WAIT_DEADLINE ? "TIMEOUT" : "PASS";
    hle_record(row, status, (uint32_t)qid, s_gal_out, GAL_DRAW_WORDS);
    /* Nothing was queued: the window would show only the pattern, so it is SKIP. */
    s_gal_skip = wait == GAL_WAIT_REJECTED || wait == GAL_WAIT_UNBUILT;
    s_gal_skip_result = wait;
    gal_window(name, f->fb);
    s_gal_skip = 0;
    return wedged;
}

/* Every draw from family `first` (geometry `first_geom` on) as SKIP records with their usual
   word counts (all 0) and `result`. */
static void gal_skip_from(uint32_t first, uint32_t first_geom, uint32_t result)
{
    static char name[40];
    static char row[48];
    s_gal_skip = 1;
    s_gal_skip_result = result;
    for (uint32_t i = first; i < GAL_FAMILY_COUNT; i++) {
        const struct gal_family *f = &gal_families[i];
        for (uint32_t k = i == first ? first_geom : 0u; k < GAL_GEOM_COUNT; k++) {
            if (((f->geoms >> k) & 1u) == 0u) {
                continue;
            }
            snprintf(name, sizeof(name), "%s-%s", f->name, gal_geoms[k].name);
            snprintf(row, sizeof(row), "%s-draw", name);
            memset(s_gal_out, 0, sizeof(s_gal_out));
            hle_record(row, "SKIP", result, s_gal_out, GAL_DRAW_WORDS);
            gal_window(name, f->fb);
        }
    }
    s_gal_skip = 0;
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
    const uint32_t span = known ? (uint32_t)width * 272u * (format == 3 ? 4u : 2u) : 0u;
    const int in_vram = (address & 0x0f800000u) == 0x04000000u;
    const uint32_t offset = address & 0x001fffffu;
    /* Diagnostic only: whether a scanned-out display would overlap the block. */
    const int overlap = known && in_vram && offset < GAL_FB_OFFSET + GAL_BLOCK_BYTES &&
                        offset + span > GAL_FB_OFFSET;
    /* #3343: draw only when no framebuffer is scanned out (result >= 0, null address); any
       scanout (the XMB keeps live data in the block) or an unreadable display refuses. */
    const int refuse = !(fb_rc >= 0 && top == NULL);
    int ge_idle = 0;
    uint32_t idle_polls = 0u;
    for (unsigned i = 0; !refuse && i < GAL_WAIT_POLLS; i++) {
        if (sceGeDrawSync(1) == PSP_GE_LIST_DONE) {
            ge_idle = 1;
            break;
        }
        idle_polls++;
        sceKernelDelayThread(GAL_WAIT_POLL_US);
    }
    const uint32_t check[9] = {(uint32_t)fb_rc, address, (uint32_t)width, (uint32_t)format,
                               offset, span, (uint32_t)(refuse | (overlap << 1)), (uint32_t)ge_idle,
                               idle_polls};
    hle_record("display-check", refuse || !ge_idle ? "SKIP" : "PASS", address, check, 9);
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    const uint32_t edram[2] = {sceGeEdramGetSize(), vram};
    /* The block is addressed from 0x04000000: a different eDRAM address skips every draw. */
    const int vram_known = (vram & 0x3fffffffu) == 0x04000000u;
    hle_record("edram", vram_known ? "PASS" : "SKIP", edram[0], edram, 2);
    if (refuse || !ge_idle || !vram_known) {
        gal_skip_from(0u, 0u, address);
        memset(s_gal_out, 0, sizeof(s_gal_out));
        hle_record("vram-restore", "SKIP", address, s_gal_out, 2);
        return 1;
    }
    s_gal_vram = (volatile uint32_t *)(uintptr_t)(0x44000000u + GAL_FB_OFFSET);
    s_gal_vtx_phys = gal_phys(s_gal_vtx);
    gal_textures();
    hle_step("vram-save");
    for (uint32_t i = 0; i < GAL_SAVE_WORDS; i++) {
        s_gal_save[i] = s_gal_vram[i];
    }
    int wedged = 0;
    for (uint32_t i = 0; !wedged && i < GAL_FAMILY_COUNT; i++) {
        const struct gal_family *f = &gal_families[i];
        for (uint32_t k = 0; k < GAL_GEOM_COUNT; k++) {
            if (((f->geoms >> k) & 1u) == 0u) {
                continue;
            }
            if (gal_draw(f, &gal_geoms[k])) {
                /* The GE stayed busy after the reset: queue nothing more; the block is still
                   restored. */
                wedged = 1;
                gal_skip_from(i, k + 1u, GAL_SKIP_WEDGED);
                break;
            }
        }
    }
    hle_step("vram-restore");
    for (uint32_t i = 0; i < GAL_SAVE_WORDS; i++) {
        s_gal_vram[i] = s_gal_save[i];
    }
    __asm__ volatile("sync" ::: "memory");
    uint32_t mismatches = 0u;
    for (uint32_t i = 0; i < GAL_SAVE_WORDS; i++) {
        mismatches += s_gal_vram[i] != s_gal_save[i];
    }
    const uint32_t restore[2] = {GAL_SAVE_WORDS, mismatches};
    hle_record("vram-restore", mismatches == 0u ? "PASS" : "FAIL", 0, restore, 2);
    return 1;
}

#endif /* GE_CASE_AA_LINE */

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
